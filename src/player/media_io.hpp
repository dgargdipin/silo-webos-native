#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "player/demuxer.hpp"      // StreamInfo, Chapter
#include "player/packet_queue.hpp" // Packet, StreamKind

namespace player {

// Identity of one I/O attempt: a session opens a segment per open/seek/audio
// switch, and a track change bumps the revision. Every packet and control
// event carries the attempt it was produced for, so a message from an
// invalidated attempt is rejected instead of being delivered to the new one.
struct AttemptKey {
    uint64_t session = 0;
    uint64_t segment = 0;
    uint64_t trackRevision = 0;
    bool operator==(const AttemptKey&) const = default;
};

// Probe result. Published as immutable inventory before any selected-stream
// packet is produced, so a source can offer its tracks (audio/subtitle
// choice) without loading or preparing the playback pipeline.
struct OpenedMedia {
    std::vector<StreamInfo> streams;
    std::vector<Chapter> chapters;
    int64_t durationNs = 0;
};

// Selected stream indexes (-1 = none) and the position prepare() resumes at.
struct IoSelection {
    int video = -1;
    int audio = -1;
    int subtitle = -1;
    int64_t startNs = 0;
};

// One elementary packet together with the attempt that produced it.
// `Packet.seq` is assigned by the producer before handoff and is the only
// ordering identity downstream (see IoEvent::lastSequence).
struct IoPacket {
    AttemptKey key;
    Packet packet;
};

struct IoEvent {
    enum class Kind {
        Opened,
        Prepared,
        SeekCompleted,
        EndOfInput,
        Failed,
        Cancelled,
        Closed,
    };

    Kind kind = Kind::Opened;
    AttemptKey key;
    // Opened: the immutable inventory (immutable because the consumer keeps
    // it while the worker continues with the selected streams).
    std::shared_ptr<const OpenedMedia> inventory;
    // EndOfInput: the last sequence number the producer pushed. Delivery must
    // not precede packets at or below it, so a consumer cannot finish ahead
    // of media that already left the producer.
    uint64_t lastSequence = 0;
    // Failed: a redacted reason (never a signed URL or credentials).
    std::string error;
};

// Producer side of the player's media I/O. Implementations own I/O, demux,
// conversion and selected media reads; they never call Starfish or the UI,
// and they publish every result (including failure and cancellation) as an
// event so a consumer never infers an unobserved fact.
class MediaIo {
public:
    virtual ~MediaIo() = default;

    virtual bool open(AttemptKey key, std::string resource) = 0;
    virtual bool prepare(AttemptKey key, IoSelection selection) = 0;
    virtual bool seek(AttemptKey key, int64_t targetNs) = 0;
    virtual bool select(AttemptKey key, IoSelection selection) = 0;

    virtual std::optional<IoEvent> pollControl() = 0;
    virtual std::optional<IoPacket> pollPacket(StreamKind kind) = 0;

    // Wake blocked work immediately; resource reclamation follows close().
    virtual void cancel(AttemptKey key) noexcept = 0;
    virtual void close(AttemptKey key) noexcept = 0;
};

} // namespace player
