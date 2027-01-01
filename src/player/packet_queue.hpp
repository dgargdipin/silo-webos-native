#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>

namespace player {

// Stream kinds mirror Starfish esData for video/audio (Kodi contract §1).
enum class StreamKind { Unknown = 0, Video = 1, Audio = 2, Subtitle = 3 };

struct Packet {
    StreamKind kind = StreamKind::Unknown;
    int streamIndex = -1;
    int64_t ptsNs = 0;
    int64_t dtsNs = 0;
    int64_t durationNs = 0;
    bool hasPts = false;
    bool hasDts = false;
    bool keyFrame = false;
    // Immutable, address-stable bytes. The producer copies elementary
    // packet bytes into this buffer once; ownership rules forbid mutation
    // or reuse until the pipeline consumption boundary is proven (M1
    // packet-lifetime spike).
    std::shared_ptr<const std::string> data;
    uint64_t seq = 0;

    int64_t feedPtsNs() const { return hasPts ? ptsNs : (hasDts ? dtsNs : 0); }
    size_t size() const { return data ? data->size() : 0; }
};

struct QueueLimits {
    size_t maxPackets = 256;
    size_t maxBytes = 16u * 1024u * 1024u;
    // Cushion fill goal for the playback hold policy, in bytes. 0 = the hold
    // policy does not refill this lane. Never above maxBytes.
    size_t targetBytes = 0;
};

// Per-lane cushion capacity policy sized from the 2026-12-14 device
// measurement: the 81.6 GB 2160p remux averages 90.9 Mbit/s, so 1 s of video is
// ~11.4 MB. Video target fill is 48 MiB (~4.4 s): the cushion a refill restores
// before playback resumes; the hard cap is 64 MiB (~5.9 s), so a full lane
// rejects the next packet instead of growing. Audio is bounded at 8 MiB (its
// byte rate is not the measured limiter, so it has no hold target). Queued
// bytes per attempt stay <= 72 MiB (75.5 MB); with the 16 MiB producer handoff
// and one retained 16 MiB pending packet the whole attempt stays under the
// ~120 MB budget. Each lane is bounded independently, so a full lane never
// stalls the other.
inline constexpr size_t kHoldVideoQueueMaxPackets = 512;
inline constexpr size_t kHoldVideoQueueTargetBytes = 24u * 1024u * 1024u;
inline constexpr size_t kHoldVideoQueueCapBytes = 64u * 1024u * 1024u;
inline constexpr size_t kHoldAudioQueueMaxPackets = 2048;
inline constexpr size_t kHoldAudioQueueCapBytes = 8u * 1024u * 1024u;

inline QueueLimits defaultVideoQueueLimits() {
    return QueueLimits{kHoldVideoQueueMaxPackets, kHoldVideoQueueCapBytes,
                       kHoldVideoQueueTargetBytes};
}
inline QueueLimits defaultAudioQueueLimits() {
    return QueueLimits{kHoldAudioQueueMaxPackets, kHoldAudioQueueCapBytes, 0};
}

enum class PushResult { Ok, FullPackets, FullBytes };

// Bounded FIFO for elementary packets. Semantics required by the Starfish
// BUFFERSTREAM feed: the head packet is retained byte-for-byte until the
// pipeline accepts it (Ok); BufferFull means "retry this identical packet
// later" — the queue never advances, drops, or mutates on rejection.
// Producer memory is bounded here alone; pacing/feed-ahead lives in
// FeedScheduler so a presentation clock cannot stall demux reads.
class PacketQueue {
public:
    explicit PacketQueue(QueueLimits limits = {}) : limits_(limits) {}

    // Takes an rvalue ref so a rejected packet stays valid for retry.
    PushResult push(Packet&& pkt);
    const Packet* head() const { return queue_.empty() ? nullptr : &queue_.front(); }
    bool popAccepted(); // remove head after pipeline Ok
    bool discardOldest(); // drop head without an accept (bounded preroll)
    void clear();

    bool empty() const { return queue_.empty(); }
    size_t size() const { return queue_.size(); }
    size_t bytes() const { return bytes_; }
    int64_t bufferedDurationNs() const {
        if (queue_.size() < 2) return 0;
        const Packet& first = queue_.front();
        const Packet& last = queue_.back();
        if ((!first.hasPts && !first.hasDts) || (!last.hasPts && !last.hasDts)) return 0;
        const int64_t d = last.feedPtsNs() - first.feedPtsNs();
        return d > 0 ? d : 0;
    }
    const QueueLimits& limits() const { return limits_; }

    uint64_t pushed() const { return pushed_; }
    uint64_t accepted() const { return accepted_; }
    uint64_t rejected() const { return rejected_; }

private:
    QueueLimits limits_;
    std::deque<Packet> queue_;
    size_t bytes_ = 0;
    uint64_t pushed_ = 0;
    uint64_t accepted_ = 0;
    uint64_t rejected_ = 0;
};

// ---- Feed scheduling ----
//
// Pacing/fairness/backpressure policy for the BUFFERSTREAM feed, kept free
// of Starfish and UI types so the host suite can replay packet traces.
// The caller owns demux/render; this class only decides which retained head
// to attempt next and when to wake.

struct FeedSchedulerConfig {
    // Per-stream accepted-media lead targets. Priority only: a stream keeps
    // being fed until maxFeedAheadNs.
    int64_t videoLeadTargetNs = 500LL * 1000 * 1000;
    int64_t audioLeadTargetNs = 500LL * 1000 * 1000;
    // Kodi MAX_FEED_AHEAD_TIME upper horizon on accepted timestamps. Production
    // TV sessions widen this via SessionConfig::feed to keep Starfish topped up.
    int64_t maxFeedAheadNs = 1600LL * 1000 * 1000;
    // Bounded work per wake. Production TV sessions widen these via
    // SessionConfig::feed for 4K DV P7 FEL + DTS/TrueHD throughput.
    int maxAttemptsPerWake = 16;
    int64_t maxWorkNs = 2LL * 1000 * 1000;
    // A refused stream is retried no earlier than this; the other stream
    // stays eligible in the same wake.
    int64_t bufferFullBackoffNs = 4LL * 1000 * 1000;
    // Upper bound for the next wake delay (UI frame cadence).
    int64_t uiIntervalNs = 16LL * 1000 * 1000;
};

enum class FeedChoice { None, Video, Audio };

enum class FeedAttempt { Accepted, Refused, Failed };

struct FeedOutcome {
    FeedAttempt attempt = FeedAttempt::Failed;
    int64_t elapsedNs = 0; // time the Feed call consumed (real or fake clock)
};

struct FeedPumpResult {
    int attempts = 0;
    int accepted = 0;
    int refused = 0;
    bool failed = false;
    int64_t workedNs = 0;
};

class FeedScheduler {
public:
    explicit FeedScheduler(FeedSchedulerConfig cfg = {}) : cfg_(cfg) {}

    // Only forward a valid (>= 0) presentation sample. The clock is
    // max(first accepted segment timestamp, presentation), so an unknown
    // or stale zero can never deadlock a stream whose first timestamp is
    // beyond the feed-ahead horizon.
    void onPresentation(int64_t ptsNs);
    // Flush/seek: drop accepted state and rebase on the first packet after
    // the seek. The presentation sample is invalidated too: after a
    // backward seek it is far ahead of the new segment and would make every
    // stream look starved (negative lead defeats the feed-ahead horizon).
    void onSeek();
    // One stream restarts (audio switch): forget its accepted-media state
    // so the new stream is reprimed from the first accepted packet. The
    // shared clock base/presentation stay valid (same timeline).
    void onStreamReset(StreamKind kind);
    // Audio switch: reset AND pace the new track from the current
    // presentation time. A track whose timestamps start behind the clock
    // would otherwise show a negative lead and feed to the queue caps
    // instead of the feed-ahead horizon.
    void onStreamReprime(StreamKind kind, int64_t presentationNs);
    // Controlled preroll escape (main-loop watchdog): before the first frame
    // a stream may be unable to reach drain under the normal horizon. When
    // set, eligibility ignores the horizon (queue caps and backoff still
    // bound the feed).
    void setPrerollEscape(bool on) { prerollEscape_ = on; }
    // The video stream has ended: nothing is left to submit, so the picture
    // clock is final and the audio that follows is paced by its own accepted
    // end instead of being held back by the feed-ahead horizon. It never
    // invents media: the clock only follows packets already accepted.
    void setAudioTail(bool on) { audioTail_ = on; }
    void onAccepted(StreamKind kind, const Packet& pkt);
    void onBufferFull(StreamKind kind, int64_t nowNs);

    bool hasAccepted(StreamKind kind) const;
    int64_t acceptedEndNs(StreamKind kind) const;
    int64_t lastAcceptedPtsNs(StreamKind kind) const;
    // Smallest accepted-media lead observed for this stream (0 before any
    // accepted packet). Negative means the stream was starved at a sample.
    int64_t minLeadNs(StreamKind kind) const;
    uint64_t refusals(StreamKind kind) const;

    // Next stream to attempt, or None when both heads are backed off or
    // beyond the horizon.
    FeedChoice choose(int64_t nowNs, const PacketQueue& videoQ, const PacketQueue& audioQ) const;
    // Monotonic delay until the next submission could be eligible.
    int64_t nextWakeDelayNs(int64_t nowNs, const PacketQueue& videoQ, const PacketQueue& audioQ) const;

    // One bounded wake: feed() receives the retained head and must return
    // an outcome without popping. Accepted heads are popped here; refused
    // heads stay identical and only that stream backs off.
    template <typename FeedFn>
    FeedPumpResult pump(int64_t nowNs, PacketQueue& videoQ, PacketQueue& audioQ, FeedFn&& feed) {
        FeedPumpResult result;
        int64_t now = nowNs;
        while (result.attempts < cfg_.maxAttemptsPerWake) {
            if (result.attempts > 0 && result.workedNs >= cfg_.maxWorkNs) break;
            const FeedChoice choice = choose(now, videoQ, audioQ);
            if (choice == FeedChoice::None) break;
            PacketQueue& q = choice == FeedChoice::Video ? videoQ : audioQ;
            const Packet* head = q.head();
            if (!head) break;
            const int64_t attemptNs = now;
            const FeedOutcome outcome = feed(choice, *head);
            ++result.attempts;
            now += outcome.elapsedNs;
            result.workedNs += outcome.elapsedNs;
            if (outcome.attempt == FeedAttempt::Accepted) {
                ++result.accepted;
                onAccepted(choice == FeedChoice::Video ? StreamKind::Video : StreamKind::Audio, *head);
                q.popAccepted();
            } else if (outcome.attempt == FeedAttempt::Refused) {
                ++result.refused;
                onBufferFull(choice == FeedChoice::Video ? StreamKind::Video : StreamKind::Audio, attemptNs);
            } else {
                result.failed = true;
                break;
            }
        }
        return result;
    }

private:
    struct Stream {
        int64_t acceptedEndNs = 0;  // greatest accepted pts + duration
        int64_t lastAcceptedPtsNs = 0; // last accepted in decode order
        bool hasAccepted = false;
        int64_t backoffUntilNs = 0;
        uint64_t accepted = 0;
        uint64_t refusals = 0;
        int64_t minLeadNs = 0;
        // Reprime floor (audio switch): the new track is paced as if it
        // already reached the presentation point, even when its own
        // timestamps start earlier.
        bool hasReprimeFloor = false;
        int64_t reprimeFloorNs = 0;
    };

    const Stream& streamFor(StreamKind kind) const {
        return kind == StreamKind::Audio ? audio_ : video_;
    }
    Stream& streamFor(StreamKind kind) { return kind == StreamKind::Audio ? audio_ : video_; }
    int64_t clockNs() const;
    int64_t leadNs(const Stream& s) const;
    int64_t targetNs(StreamKind kind) const {
        return kind == StreamKind::Audio ? cfg_.audioLeadTargetNs : cfg_.videoLeadTargetNs;
    }
    bool eligible(const Stream& s, int64_t nowNs) const;

    FeedSchedulerConfig cfg_;
    Stream video_;
    Stream audio_;
    bool presentationKnown_ = false;
    int64_t presentationPtsNs_ = 0;
    bool prerollEscape_ = false;
    bool audioTail_ = false;
    bool baseKnown_ = false;
    int64_t basePtsNs_ = 0;
};

// ---- Progress watchdog ----
//
// Feed-stage health policy on a caller-supplied clock (fake in tests).
// Accepted packets alone must not postpone the first-frame decision: a
// stream can accept packets forever and still decode nothing, so the
// first-frame deadline is absolute from (load completion) and the preroll
// escape it enables is itself time-bounded. After the first frame the
// ordinary no-progress deadline applies. Drain/EOS owns the timeout from
// the moment the caller disarms it.
struct ProgressWatchdogConfig {
    int64_t firstFrameDeadlineNs = 5000LL * 1000 * 1000;
    int64_t prerollEscapeNs = 5000LL * 1000 * 1000;
    int64_t noProgressDeadlineNs = 15000LL * 1000 * 1000;
};

enum class WatchdogAction { None, PrerollEscape, Fail };

class ProgressWatchdog {
public:
    explicit ProgressWatchdog(ProgressWatchdogConfig cfg = {}) : cfg_(cfg) {}

    // Load/seek: restart the absolute deadline and progress sampling. The
    // counters are cumulative pipeline values, so a seek passes its current
    // baseline; otherwise an old frame count would look like fresh progress.
    void reset(int64_t nowNs, uint64_t frameReady = 0, uint64_t acceptedPackets = 0) {
        armed_ = true;
        started_ = true;
        startedAtNs_ = nowNs;
        lastProgressNs_ = nowNs;
        escapeAtNs_ = 0;
        escape_ = false;
        haveFrame_ = false;
        frameReady_ = frameReady;
        accepted_ = acceptedPackets;
    }
    // Drain/EOS transition: the stage timeout owns the run from here.
    void disarm() { armed_ = false; }

    WatchdogAction tick(int64_t nowNs, bool loaded, uint64_t frameReady,
                        uint64_t acceptedPackets) {
        if (!armed_) return WatchdogAction::None;
        if (!started_) reset(nowNs);
        if (!loaded) {
            // No pipeline yet: a load timeout is reported elsewhere, so the
            // first-frame deadline starts when loading completes.
            startedAtNs_ = nowNs;
            lastProgressNs_ = nowNs;
            frameReady_ = frameReady;
            accepted_ = acceptedPackets;
            return WatchdogAction::None;
        }
        const bool frameAdvanced = frameReady > frameReady_;
        if (frameReady != frameReady_ || acceptedPackets != accepted_) {
            frameReady_ = frameReady;
            accepted_ = acceptedPackets;
            lastProgressNs_ = nowNs;
        }
        if (frameAdvanced) {
            haveFrame_ = true;
            escape_ = false; // a frame ends the preroll phase for good
        }
        if (!haveFrame_) {
            const int64_t elapsedNs = nowNs - startedAtNs_;
            if (!escape_ && elapsedNs >= cfg_.firstFrameDeadlineNs) {
                escape_ = true;
                escapeAtNs_ = nowNs;
                return WatchdogAction::PrerollEscape;
            }
            if (escape_ && nowNs - escapeAtNs_ >= cfg_.prerollEscapeNs)
                return WatchdogAction::Fail;
        }
        if (nowNs - lastProgressNs_ >= cfg_.noProgressDeadlineNs)
            return WatchdogAction::Fail;
        return WatchdogAction::None;
    }

    bool prerollEscape() const { return escape_; }

private:
    ProgressWatchdogConfig cfg_;
    bool armed_ = true;
    bool started_ = false;
    int64_t startedAtNs_ = 0;
    int64_t lastProgressNs_ = 0;
    int64_t escapeAtNs_ = 0;
    bool escape_ = false;
    bool haveFrame_ = false;
    uint64_t frameReady_ = 0;
    uint64_t accepted_ = 0;
};

} // namespace player
