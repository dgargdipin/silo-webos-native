#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "player/media_io.hpp"

namespace player {

// Concrete MediaIo (Astra I2, Contract A): the only place that opens, probes,
// reads, seeks, converts and closes media, and it does all of it on one
// dedicated thread.
//
// - One Demuxer and its AVIO belong to the worker thread for an attempt's
//   whole lifetime; nothing else touches them. The caller only enqueues
//   commands and polls the handoff, so no media I/O runs on the frame thread.
// - Attempt identity is on every command, packet and event, and its components
//   move independently (see AttemptKey): open() adopts a new session, a seek
//   advances the segment and a selection advances the track revision, each
//   admitted against the current attempt instead of by whole-key equality.
//   Stale packets/events are refused by the handoff at the producer boundary
//   and dropped again here at the consumer boundary.
// - Cancellation reaches the transfer itself: cancel() requests the
//   stop_source the demuxer and RangeAvio already observe, so an in-flight
//   open/probe/read/seek aborts instead of waiting for the source, and a
//   producer blocked on a full lane wakes with a refusal.
// - close() only requests and wakes; the worker reclaims the attempt that owns
//   the demuxer and proves it through acknowledgeClosed() for that attempt, so
//   no caller ever joins the thread and a superseded attempt is never answered
//   by a newer one's reclamation.
// - Video conversion (AVCC -> Annex-B) runs on the worker thread. A
//   conversion failure is Failed evidence, never a pass-through of the
//   unconverted bytes.
// - The selected subtitle track is extracted on this same thread into a bounded
//   lane of its own (see SubtitleKey). A full subtitle lane drops its oldest cue
//   instead of parking the producer, so a subtitle backlog can never stall
//   video/audio, and the lane's sequence is not the A/V one, so a cue can never
//   satisfy the A/V EndOfInput watermark.
// - A subtitle packet is retained in a bounded window as it is read, whether or
//   not its track is extracted: the read loop runs ahead of the picture, so a
//   track enabled mid-playback would otherwise have already lost the cue that is
//   about to be due (F035). A selection is handed the window in read order; a
//   seek clears it, because it describes the segment it left.
// - EndOfInput is published only after the demuxer is drained and every read
//   packet was pushed or counted (filtered/refused), and it carries the last
//   pushed sequence as watermark.
//
// Return values of open/prepare/seek/select mean "admitted", never "done":
// the outcome of the work is an event
// (Opened/Prepared/SeekCompleted/SelectCompleted/Failed).
class MediaIoWorker final : public MediaIo {
public:
    struct Config {
        // Handoff budget: one packet lane per stream and a combined byte
        // budget. The worker respects it by blocking its own thread, so a
        // source can never read ahead of the consumer's packet capacity.
        QueueLimits limits{};
        size_t controlCapacity = 64;
        // Subtitle lane bound. A cue above the byte budget is dropped rather
        // than stalling the read loop that also feeds video and audio.
        size_t subtitleCapacity = 64;
        size_t subtitleMaxBytes = 4u * 1024u * 1024u;
        // Per-track rolling window of cues the read loop has seen, replayed to
        // every selection so unselected PGS/text tracks in multi-track MKVs
        // cannot evict the selected track's packets.
        size_t subtitleBacklogCapacity = 64;
        size_t subtitleBacklogPerTrackMaxBytes = 1u * 1024u * 1024u;
        size_t subtitleBacklogTotalMaxBytes = 6u * 1024u * 1024u;
        // Host fixtures are well-formed, so the conversion failure path cannot
        // be produced from them. Set only by the test that pins "a failed
        // conversion is Failed, never a pass-through".
        bool failConversion = false;
        // Adaptive transport defaults/override for opens that do not supply
        // explicit per-attempt options. Default Auto; Single force-disables lane 2.
        RangeAvio::TransportConfig transport;
    };

    // Honest accounting for one worker. packetsRead == packetsPushed +
    // subtitlePacketsPushed + packetsFiltered + packetsRefused + packetsFailed
    // once an attempt stops; none of these ever counts a packet that was
    // silently discarded.
    struct Stats {
        uint64_t packetsRead = 0;      // read from the demuxer
        uint64_t packetsPushed = 0;    // handed to the consumer
        uint64_t subtitlePacketsPushed = 0; // cues handed to the subtitle lane
        uint64_t packetsFiltered = 0;  // non-selected streams, never pushed
        uint64_t packetsRefused = 0;   // handoff refused the push (attempt ended)
        uint64_t packetsFailed = 0;    // conversion failure or over the byte budget
        uint64_t packetsConverted = 0; // video packets converted to Annex-B
        uint64_t bytesPushed = 0;      // payload bytes handed off
        uint64_t staleDropped = 0;     // packets/events from a superseded attempt
        uint64_t controlsDropped = 0;  // control evidence nobody could receive
        uint64_t subtitleDropped = 0;  // cues dropped because the subtitle lane was full
        uint64_t subtitleStaleDropped = 0; // cues from a superseded subtitle identity
        uint64_t subtitleBacklogDropped = 0; // retained cues evicted by the window bound
    };

    MediaIoWorker();
    explicit MediaIoWorker(Config config);
    ~MediaIoWorker() override;

    MediaIoWorker(const MediaIoWorker&) = delete;
    MediaIoWorker& operator=(const MediaIoWorker&) = delete;

    // Starts a new attempt (session). A session is opened once: a reopen needs a
    // new session id, because the handoff cannot reset a cancellation for a key
    // it already holds.
    bool open(AttemptKey key, std::string resource) override;
    bool openWithOptions(AttemptKey key, std::string resource,
                         const MediaOpenOptions& options) override;
    // Applies the selection, initializes conversion and positions at
    // selection.startNs before reading begins.
    bool prepare(AttemptKey key, IoSelection selection) override;
    // Must carry the attempt's new segment (see AttemptKey).
    bool seek(AttemptKey key, int64_t targetNs) override;
    // Changes the selected tracks only; selection.startNs belongs to prepare()
    // and seek(). Must carry the attempt's new trackRevision. Takes effect at
    // the next packet boundary, so the media already handed off keeps its
    // stream identity, and publishes SelectCompleted.
    bool select(AttemptKey key, IoSelection selection) override;

    std::optional<IoEvent> pollControl() override;
    std::optional<IoPacket> pollPacket(StreamKind kind) override;
    bool selectSubtitle(AttemptKey key, int streamIndex) override;
    std::optional<IoSubtitlePacket> pollSubtitlePacket() override;
    SubtitleIoState subtitleState() const override;
    std::optional<RangeAvio::Stats> ioStats() const override;

    void cancel(AttemptKey key) noexcept override;
    void close(AttemptKey key) noexcept override;
    // Bounded shutdown: request stop/cancel every attempt and wake the thread
    // without joining. stopped() becomes true after the worker has released its
    // demuxer/attempts; joinIfStopped() joins that finished thread and returns
    // false while the worker is still live (never destroy beneath a live worker).
    void requestStop() noexcept;
    bool stopped() const;
    bool joinIfStopped();

    // Bounded proof that the worker released the attempt's resources, and that
    // close() was acknowledged exactly once for that session.
    bool waitClosed(AttemptKey key, std::chrono::milliseconds timeout);
    bool closed(AttemptKey key) const;
    Stats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
