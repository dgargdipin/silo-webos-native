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
};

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
    // Kodi MAX_FEED_AHEAD_TIME upper horizon on accepted timestamps.
    int64_t maxFeedAheadNs = 1600LL * 1000 * 1000;
    // Bounded work per wake.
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
    // Controlled preroll escape (main-loop watchdog): before the first frame
    // a stream may be unable to reach drain under the normal horizon. When
    // set, eligibility ignores the horizon (queue caps and backoff still
    // bound the feed).
    void setPrerollEscape(bool on) { prerollEscape_ = on; }
    void onAccepted(StreamKind kind, const Packet& pkt);
    void onBufferFull(StreamKind kind, int64_t nowNs);

    bool hasAccepted(StreamKind kind) const;
    int64_t acceptedEndNs(StreamKind kind) const;
    int64_t lastAcceptedPtsNs(StreamKind kind) const;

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
    bool baseKnown_ = false;
    int64_t basePtsNs_ = 0;
};

} // namespace player
