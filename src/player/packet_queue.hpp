#pragma once

#include <cstdint>
#include <deque>
#include <limits>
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
    // Kodi MAX_FEED_AHEAD_TIME starting heuristic (contract §1).
    int64_t maxFeedAheadNs = 1600LL * 1000 * 1000;
};

enum class PushResult { Ok, FullPackets, FullBytes, TooFarAhead };

// Bounded FIFO for elementary packets. Semantics required by the Starfish
// BUFFERSTREAM feed: the head packet is retained byte-for-byte until the
// pipeline accepts it (Ok); BufferFull means "retry this identical packet
// later" — the queue never advances, drops, or mutates on rejection.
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

    void setPresentationPtsNs(int64_t ptsNs, bool known) {
        presentationPtsNs_ = ptsNs;
        presentationKnown_ = known;
    }
    int64_t presentationPtsNs() const { return presentationPtsNs_; }
    bool presentationKnown() const { return presentationKnown_; }

    uint64_t pushed() const { return pushed_; }
    uint64_t accepted() const { return accepted_; }
    uint64_t rejected() const { return rejected_; }

private:
    QueueLimits limits_;
    std::deque<Packet> queue_;
    size_t bytes_ = 0;
    int64_t presentationPtsNs_ = 0;
    bool presentationKnown_ = false;
    uint64_t pushed_ = 0;
    uint64_t accepted_ = 0;
    uint64_t rejected_ = 0;
};

} // namespace player
