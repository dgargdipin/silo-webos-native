#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/load_payload.hpp"
#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"

namespace player {

// What this file can be played as, or why it cannot. Decided before any
// pipeline call so a refusal is never discovered after quality was dropped.
struct RoutePlan {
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
    // Audio: the single active route. streamIndex -1 with hasAudioStreams
    // false means the file has no audio at all.
    AudioRoute audio;
    bool hasAudioStreams = false;
    int64_t durationNs = 0;
    std::string error; // non-empty => refuse to play

    bool playable() const { return error.empty(); }
};

// Pure route decision over an opened demuxer (no demux reads, no pipeline).
// Refuses: no/ambiguous video, unsupported or ambiguous Dolby Vision, an
// unsupported highest-priority audio track (never silently substituted),
// and multiple video tracks.
RoutePlan planPlaybackRoute(const Demuxer& demux);

struct CoreConfig {
    int64_t loadTimeoutMs = 15000;
    int64_t firstFrameTimeoutMs = 20000;
    int64_t stallTimeoutMs = 15000;
    int64_t drainTimeoutMs = 15000;
    int maxReadsPerTick = 64;
    // A single packet larger than this can never fit a queue: refuse it
    // explicitly instead of losing it.
    size_t maxPacketBytes = 16u * 1024u * 1024u;
    QueueLimits videoLimits;
    QueueLimits audioLimits;
};

enum class CoreState { Idle, Loading, Playing, Paused, Draining, Done, Failed };

struct CoreSnapshot {
    CoreState state = CoreState::Idle;
    std::string error;
    // Presentation is only ever published from pipeline callbacks.
    bool hasPresentation = false;
    int64_t presentationNs = 0;
    int64_t requestedStartNs = 0;
    bool firstFrameSeen = false;
    bool eosRequested = false;
    uint64_t fedVideo = 0, fedAudio = 0, refused = 0;
    // Packets that reached the session but are not part of the active route
    // (other audio tracks, subtitles, unknown/data streams).
    uint64_t skipped = 0;
};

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
    };

    PlaybackCore(Demuxer& demux, PipelineAdapter& pipe, CoreConfig cfg = {});
    PlaybackCore(const PlaybackCore&) = delete;
    PlaybackCore& operator=(const PlaybackCore&) = delete;

    // Plan + demux seek to the start position + Load. Play stays owned by
    // the adapter's LOADCOMPLETED path; this never issues a duplicate Play.
    bool start(const StartSpec& spec, std::string& error);
    // Ingest/feed/lifecycle step. Called once per frame.
    void tick(int64_t nowNs);
    bool pause(std::string& error);
    bool resume(std::string& error);
    bool seek(int64_t targetNs, std::string& error);
    void stop(std::string& error);

    const CoreSnapshot& snapshot() const { return snap_; }
    const RoutePlan& route() const { return route_; }

private:
    void fail(const std::string& why);
    bool drainFromDemux();
    void feedQueues(int64_t nowNs);
    bool pushPacket(Packet&& pkt);
    void serviceLifecycle(int64_t nowNs);
    void enterDraining(int64_t nowNs);
    int64_t nowMs() const;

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
    int64_t stageStartMs_ = 0;
    int64_t lastProgressMs_ = 0;
    uint64_t lastFrameReady_ = 0;
    uint64_t lastAccepted_ = 0;
    uint64_t eosBaseline_ = 0;
    uint64_t generation_ = 0;
};

} // namespace player
