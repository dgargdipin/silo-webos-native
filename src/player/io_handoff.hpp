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
// - Attempt identity is component-wise (see AttemptKey): the handoff holds the
//   current key, advances it on seek/select, and admits packets and events only
//   for that exact key. Anything that arrives for the previous segment or
//   revision is stale, at the producer and at the consumer boundary.
// - Control events have their own bounded queue, so saturation of the packet
//   lanes can never withhold Opened/Failed/EndOfInput/Closed evidence. A
//   producer waits for control capacity instead of expiring the evidence.
// - Terminal evidence (Failed/Cancelled/Closed) has a queue of its own: it is
//   never refused for control capacity and never waits behind media or a
//   blocked EndOfInput.
// - Packet lanes are bounded per stream (packet count) and together (bytes),
//   so neither a video burst nor an audio burst can grow memory unbounded.
// - Packet payloads are the existing immutable Packet data pointer; nothing
//   here copies, merges or mutates media bytes.
// - A push blocks only while capacity is owed to it. Cancellation, a close
//   request, a superseding attempt and an advancing identity all wake it with
//   `false`.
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

    // Adopt the attempt (session) the controller now wants. Must be called
    // before open() for that key. Any other session is invalidated: its
    // buffered packets and events are discarded (counted in stats) and its
    // blocked producers wake with `false`.
    void beginAttempt(AttemptKey key);
    // Advance the current attempt to the identity a seek (new segment) or a
    // selection (new track revision) carries. Refused unless the key keeps the
    // session and moves forward, so a repeated or older key cannot retarget the
    // attempt. Accepted: buffered media and pending evidence from the previous
    // segment/revision are discarded and a blocked producer wakes.
    bool advanceAttempt(AttemptKey key);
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
    // then acknowledgeClosed(). Queued media and ordinary evidence belong to
    // the delivery that is ending, so they are discarded immediately: nothing
    // may be retrieved after the acknowledgement. Like cancel(), it refuses
    // new success evidence.
    void requestClose(AttemptKey key);
    // Close acknowledgement: blocks until the producer reports this attempt
    // reclaimed, or (timed overload) until the timeout expires. Settled per
    // session, so a later attempt's acknowledgement never hides an earlier one.
    bool waitClosed(AttemptKey key);
    bool waitClosed(AttemptKey key, std::chrono::milliseconds timeout);
    bool closed(AttemptKey key) const;

    // ---- producer ----

    // Blocks while the lane has capacity to wait for, then queues the packet.
    // Returns false only when the attempt is no longer alive (superseded,
    // cancelled, closing, new segment/revision), the kind does not cross this
    // handoff (subtitles are decoded in the worker), or the packet alone
    // exceeds the byte budget. Every false means "report Failed", never "drop
    // the packet".
    bool pushPacket(IoPacket packet);
    // Never waits for packet capacity. Waits, when it has to, for ordinary
    // control capacity: control evidence is not optional, so a full queue parks
    // the producer until the consumer polls instead of expiring the event.
    // Returns false only when the attempt is invalidated (superseded,
    // cancelled, closing, failed), which is the producer's signal to stop.
    // Terminal events (Failed/Cancelled/Closed) never wait at all.
    bool pushControl(IoEvent event);
    // Liveness check between pushes: false once the attempt is superseded,
    // cancelled, closing or has already failed, so long-running producer work
    // stops there too.
    bool attemptAlive(AttemptKey key) const;
    // The producer's reclamation proof; settles waitClosed() for that session.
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
    // bounded history is enough; an older session stays "not acknowledged"
    // rather than being answered by a newer attempt's acknowledgement.
    static constexpr size_t kMaxCloseAcks = 8;
    static int laneIndex(StreamKind kind);
    static bool isTerminal(IoEvent::Kind kind);

    bool isCurrentLocked(AttemptKey key) const;
    bool sameSessionLocked(AttemptKey key) const;
    bool advancesLocked(AttemptKey key) const;
    bool eofBlockedLocked(uint64_t watermark) const;
    bool closedLocked(AttemptKey key) const;
    bool invalidatedLocked(AttemptKey key) const;
    void discardLanesLocked();
    void discardControlLocked();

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

    // Per-session close acknowledgements: the controller can still prove an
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
