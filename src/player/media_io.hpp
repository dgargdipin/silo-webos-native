#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "player/demuxer.hpp"      // StreamInfo, Chapter
#include "player/packet_queue.hpp" // Packet, StreamKind
#include "player/range_avio.hpp"   // RangeAvio::Stats

namespace player {

// Identity of one I/O attempt. The components move independently, so a command
// is admitted against the session it belongs to instead of requiring the whole
// key to repeat:
//
// - `session` names one opened source. It never repeats within a worker, so a
//   reopen is a new session and a superseded attempt stays identifiable.
// - `segment` advances on every seek: a seek carries the new segment, and media
//   from the previous segment is stale at once.
// - `trackRevision` advances on every track selection: a selection carries the
//   new revision, and media from the previous revision is stale at once.
//
// Every packet and control event carries the key it was produced for, so a
// message from an invalidated segment or revision is rejected instead of being
// delivered as the new one.
struct AttemptKey {
    uint64_t session = 0;
    uint64_t segment = 0;
    uint64_t trackRevision = 0;
    bool operator==(const AttemptKey&) const = default;
};

// Private per-attempt open policy/expectations supplied by PlayerSession from
// a resolved Ether direct-play grant. A grant-bound open ALWAYS selects the
// Strict RangeAvio policy; Standard is never a fallback for a grant.
struct MediaOpenOptions {
    RangeAvio::RangePolicy rangePolicy = RangeAvio::RangePolicy::Standard;
    std::optional<RangeAvio::GrantExpectations> grant;
    // Adaptive two-lane Auto transport (Single override). Defaults to Auto;
    // Standard/legacy links remain single-lane via the strict identity guard.
    RangeAvio::TransportConfig transport;
};

// Probe result. Published as immutable inventory before any selected-stream
// packet is produced, so a source can offer its tracks (audio/subtitle
// choice) without loading or preparing the playback pipeline.
struct OpenedMedia {
    // Stable digest of the bytes behind the resource, and what it is worth:
    // Verified for a strong validator, Uncertain when only the locator and
    // total length were observed (see uncertainIdentity), Unknown when the
    // source proved nothing (a local path has its own stat identity instead).
    // A weak identity may support an explicitly uncertain resume offer and
    // nothing else; neither digest ever contains the locator or its query.
    std::string resourceIdentity;
    std::string uncertainIdentity;
    media::IdentityStrength identityStrength = media::IdentityStrength::Unknown;
    // True only when the opened attempt was grant-bound and the first real
    // range validated every pinned grant expectation before bytes published.
    bool directPlayBytesVerified = false;
    std::vector<StreamInfo> streams;
    std::vector<Chapter> chapters;
    std::vector<FontAttachment> fontAttachments;
    int64_t durationNs = 0;
};

// Selected stream indexes (-1 = none) and the position prepare() resumes at.
struct IoSelection {
    int video = -1;
    int audio = -1;
    int subtitle = -1;
    int64_t startNs = 0;
    bool transcodeAudioToAc3 = false;
};

// Identity of one subtitle extraction. It has a revision of its own because a
// subtitle-only change must never invalidate A/V media in flight: the A/V
// AttemptKey keeps its trackRevision and its handoff lanes, while this one
// advances and makes every cue of the previous selection stale.
struct SubtitleKey {
    uint64_t session = 0;
    uint64_t segment = 0;
    uint64_t revision = 0;
    bool operator==(const SubtitleKey&) const = default;
};

// One elementary subtitle packet with the subtitle identity that produced it.
// `Packet.seq` is this lane's own counter, never the A/V sequence, so a cue can
// neither be ordered against A/V media nor satisfy the A/V EOF watermark.
struct IoSubtitlePacket {
    SubtitleKey key;
    Packet packet;
};

// What the subtitle lane knows about itself. Polled instead of pushed: a
// subtitle backlog is disposable, so its evidence must never block the thread
// that also reads video and audio.
struct SubtitleIoState {
    SubtitleKey key;
    int streamIndex = -1;        // track now extracted (-1 = off)
    bool endOfInput = false;     // this lane's own end, not the A/V one
    uint64_t lastSequence = 0;   // last cue pushed on this lane
    uint64_t dropped = 0;        // cues dropped because the lane was full
    // Diagnostics of the chain a viewer's report is about: how many subtitle
    // packets the demuxer produced, and how many were dropped because their
    // identity was already superseded. An attempt whose read is ahead of the
    // selection shows produced > lastSequence at the instant it was enabled, so
    // a track that never shows a cue is explainable instead of silent.
    uint64_t produced = 0;
    uint64_t stale = 0;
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
        SelectCompleted,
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
    // Prepared/SeekCompleted/SelectCompleted: the selection the worker now
    // applies, so a controller can wait for the selection it asked for instead
    // of inferring it from the packets that follow. A selected subtitle stream
    // is part of this evidence: subtitle cues are produced where they are
    // rendered, never as handoff packets, so the selection would otherwise be
    // unobservable.
    IoSelection selection;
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
    // Production grant path opens with private strict expectations. Existing
    // producers that do not know about direct play keep working via open().
    virtual bool openWithOptions(AttemptKey key, std::string resource,
                                 const MediaOpenOptions& options) {
        (void)options;
        return open(key, std::move(resource));
    }
    virtual bool prepare(AttemptKey key, IoSelection selection) = 0;
    // Must carry the attempt's new segment; a repeated or older key is refused
    // rather than retargeted at the old one.
    virtual bool seek(AttemptKey key, int64_t targetNs) = 0;
    // Must carry the attempt's new trackRevision; publishes SelectCompleted.
    virtual bool select(AttemptKey key, IoSelection selection) = 0;

    virtual std::optional<IoEvent> pollControl() = 0;
    virtual std::optional<IoPacket> pollPacket(StreamKind kind) = 0;

    // Subtitle extraction is a lane of its own: decoded where they are
    // rendered, never as handoff packets. `key` names the A/V attempt as it is
    // (a subtitle-only change must not flush healthy video/audio) and
    // streamIndex -1 turns extraction off. The new subtitle identity is
    // published through subtitleState(). A track selected after the read loop
    // already passed its cues is handed the cues the producer retained for it,
    // so a selection is never empty because of read-ahead.
    virtual bool selectSubtitle(AttemptKey key, int streamIndex) {
        (void)key;
        (void)streamIndex;
        return false;
    }
    virtual std::optional<IoSubtitlePacket> pollSubtitlePacket() { return std::nullopt; }
    virtual SubtitleIoState subtitleState() const { return {}; }
    // Transport evidence for the attempt's HTTP source; nullopt for a local
    // source or a producer that does not measure. Safe to poll from the frame
    // thread: the producer publishes a snapshot under its own lock.
    virtual std::optional<RangeAvio::Stats> ioStats() const { return std::nullopt; }

    // Wake blocked work immediately; resource reclamation follows close().
    virtual void cancel(AttemptKey key) noexcept = 0;
    virtual void close(AttemptKey key) noexcept = 0;
};

} // namespace player
