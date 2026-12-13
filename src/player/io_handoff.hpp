#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

#include "player/media_io.hpp"

namespace player {

// Bounded producer/consumer handoff between a media worker (producer) and the
// playback controller (consumer). It carries one attempt at a time:
//
// - Control events have their own bounded queue, so saturation of the packet
//   lanes can never withhold Opened/Failed/EndOfInput/Closed evidence.
// - Terminal evidence (Failed/Cancelled/Closed) has a queue of its own: it is
//   never refused for control capacity and never waits behind media or a
//   blocked EndOfInput.
// - Packet lanes are bounded per stream (packet count) and together (bytes),
//   so neither a video burst nor an audio burst can grow memory unbounded.
// - Packet payloads are the existing immutable Packet data pointer; nothing
//   here copies, merges or mutates media bytes.
// - A push blocks only while capacity is owed to it. Cancellation, a close
//   request and a superseding attempt all wake it with `false`.
// - EndOfInput is withheld while a buffered packet at or below its sequence
//   watermark is still pending, so the consumer cannot finish ahead of media
//   the producer already handed off.
class IoHandoff {
public:
    // limits.maxPackets bounds each stream lane, limits.maxBytes bounds both
    // lanes together (the combined handoff memory budget).
    explicit IoHandoff(QueueLimits limits = {}, size_t controlCapacity = 64);

    IoHandoff(const IoHandoff&) = delete;
    IoHandoff& operator=(const IoHandoff&) = delete;

    // ---- consumer ----

    // Adopt the attempt the controller now wants. Must be called before
    // open() for that key. Any other attempt is invalidated: its buffered
    // packets and events are discarded (counted in stats) and its blocked
    // producers wake with `false`.
    void beginAttempt(AttemptKey key);
    std::optional<IoPacket> pollPacket(StreamKind kind);
    std::optional<IoEvent> pollControl();
    // Stop the attempt now: discard its buffered media and pending events and
    // wake blocked producers. Idempotent, and ignored for a key that is not
    // the current attempt. Terminal events the producer still pushes for this
    // key are accepted, so cancellation evidence is not lost; from here on
    // Opened/Prepared/SeekCompleted/EndOfInput for this attempt are refused,
    // because a cancelled attempt has no success to publish.
    void cancel(AttemptKey key);
    // Stop and reclaim: the producer stops producing, releases resources and
    // then acknowledgeClosed(). Buffered media is left for the superseding
    // attempt to discard. Like cancel(), it refuses new success evidence.
    void requestClose(AttemptKey key);
    // Close acknowledgement: blocks until the producer reports this exact key
    // reclaimed, or (timed overload) until the timeout expires. Settled per
    // attempt, so a later attempt's acknowledgement never hides an earlier
    // one.
    bool waitClosed(AttemptKey key);
    bool waitClosed(AttemptKey key, std::chrono::milliseconds timeout);
    bool closed(AttemptKey key) const;

    // ---- producer ----

    // Blocks while the lane has capacity to wait for, then queues the packet.
    // Returns false only when the attempt is no longer alive (superseded,
    // cancelled, closing), the kind does not cross this handoff (subtitles
    // are decoded in the worker), or the packet alone exceeds the byte
    // budget. Every false means "report Failed", never "drop the packet".
    bool pushPacket(IoPacket packet);
    // Never waits for packet capacity. Returns false when the ordinary control
    // queue is full, the key is not the current attempt, or a success/position
    // event arrives after invalidation; the producer keeps the event and
    // retries, so control evidence is never dropped silently. Terminal events
    // (Failed/Cancelled/Closed) are always accepted for the current attempt.
    bool pushControl(IoEvent event);
    // Liveness check between pushes: false once the attempt is superseded,
    // cancelled or closing, so long-running producer work stops there too.
    bool attemptAlive(AttemptKey key) const;
    // The producer's reclamation proof; settles waitClosed() for that key.
    void acknowledgeClosed(AttemptKey key);

    struct Stats {
        uint64_t pushed = 0;            // packets queued
        uint64_t popped = 0;            // packets taken by the consumer
        uint64_t rejected = 0;          // pushes refused (see pushPacket)
        uint64_t dropped = 0;           // buffered packets discarded as stale
        uint64_t controlsRejected = 0;  // control pushes refused or discarded
    };
    Stats stats() const;

    size_t buffered(StreamKind kind) const;
    size_t bytes() const;

private:
    static constexpr size_t kLaneCount = 2;
    // Closed acknowledgements are queried within the attempt's lifecycle, so a
    // bounded history is enough; older keys stay "not acknowledged" rather
    // than being answered by a newer attempt's acknowledgement.
    static constexpr size_t kMaxCloseAcks = 8;
    static int laneIndex(StreamKind kind);
    static bool isTerminal(IoEvent::Kind kind);

    bool isCurrentLocked(AttemptKey key) const;
    bool eofBlockedLocked(uint64_t watermark) const;
    bool closedLocked(AttemptKey key) const;
    void discardLanesLocked();

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    const QueueLimits limits_;
    const size_t controlCapacity_;

    // Current attempt. Queued media always belongs to key_; a new attempt
    // discards the previous one instead of mixing segments.
    bool hasKey_ = false;
    AttemptKey key_;
    bool cancelled_ = false;
    bool closeRequested_ = false;
    uint64_t lastPushedSeq_ = 0;

    // Per-attempt close acknowledgements: the controller can still prove an
    // earlier attempt's resources are gone after a newer one is adopted.
    std::deque<AttemptKey> closed_;

    std::deque<IoPacket> lanes_[kLaneCount];
    size_t bytes_ = 0;
    std::deque<IoEvent> control_;
    // Failed/Cancelled/Closed for the current attempt, outside the ordinary
    // control capacity. `terminalSeen_` records that Failed/Cancelled was
    // published, so later success evidence is refused rather than queued.
    std::deque<IoEvent> terminal_;
    bool terminalSeen_ = false;
    Stats stats_;
};

} // namespace player
