#pragma once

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
// - Attempt identity is on every command, packet and event, and it is
//   component-wise: the session names the opened source, a seek carries the
//   new segment and a selection the new track revision. open() adopts a new
//   session and requests stop on the previous one, so a superseded attempt
//   cannot keep the source busy; a seek/selection advances the current one and
//   the handoff discards the previous segment's media from that instant. Stale
//   packets/events are refused by the handoff at the producer boundary and
//   dropped again here at the consumer boundary.
// - Cancellation reaches the transfer itself: cancel() requests the
//   stop_source the demuxer and RangeAvio already observe, so an in-flight
//   open/probe/read/seek aborts instead of waiting for the source, and a
//   producer blocked on a full lane wakes with a refusal.
// - close() only requests and wakes; the worker reclaims the demuxer and
//   proves it through acknowledgeClosed(), so no caller ever joins the thread.
//   Reclamation belongs to the attempt that owns the resources, so closing an
//   attempt that is superseded while its transfer runs is acknowledged for
//   that attempt once the transfer returned, never for whatever attempt is
//   current by then.
// - Video conversion (AVCC -> Annex-B) runs on the worker thread. A
//   conversion failure is Failed evidence, never a pass-through of the
//   unconverted bytes.
// - EndOfInput is published only after the demuxer is drained and every read
//   packet was pushed or counted (filtered/refused/failed), and it carries the
//   last pushed sequence as watermark. Control evidence never expires: a full
//   control queue parks the worker until the consumer polls.
//
// Return values of open/prepare/seek/select mean "admitted", never "done":
// the outcome of the work is an event (Opened/Prepared/SeekCompleted/
// SelectCompleted/Failed).
class MediaIoWorker final : public MediaIo {
public:
    struct Config {
        // Handoff budget: one packet lane per stream and a combined byte
        // budget. The worker respects it by blocking its own thread, so a
        // source can never read ahead of the consumer's packet capacity.
        QueueLimits limits{};
        size_t controlCapacity = 64;
        // Host fixtures are well-formed, so the conversion failure path cannot
        // be produced from them. Set only by the test that pins "a failed
        // conversion is Failed, never a pass-through".
        bool failConversion = false;
    };

    // Honest accounting for one worker. packetsRead == packetsPushed +
    // packetsFiltered + packetsRefused + packetsFailed once an attempt stops;
    // none of these ever counts a packet that was silently discarded.
    struct Stats {
        uint64_t packetsRead = 0;      // read from the demuxer
        uint64_t packetsPushed = 0;    // handed to the consumer
        uint64_t packetsFiltered = 0;  // non-selected streams, never pushed
        uint64_t packetsRefused = 0;   // handoff refused the push (attempt ended)
        uint64_t packetsFailed = 0;    // conversion or size rejection ended the attempt
        uint64_t packetsConverted = 0; // video packets converted to Annex-B
        uint64_t bytesPushed = 0;      // payload bytes handed off
        uint64_t staleDropped = 0;     // packets/events from a superseded attempt
        uint64_t controlsDropped = 0;  // control evidence nobody could receive
    };

    MediaIoWorker();
    explicit MediaIoWorker(Config config);
    ~MediaIoWorker() override;

    MediaIoWorker(const MediaIoWorker&) = delete;
    MediaIoWorker& operator=(const MediaIoWorker&) = delete;

    // Starts a new attempt. A session is opened once: a reopen uses a new
    // session, so a superseded attempt stays identifiable for its own close
    // acknowledgement.
    bool open(AttemptKey key, std::string resource) override;
    // Applies the selection, initializes conversion and positions at
    // selection.startNs before reading begins.
    bool prepare(AttemptKey key, IoSelection selection) override;
    // The key must carry the new segment; the previous segment's queued
    // packets and EOF are discarded on admission.
    bool seek(AttemptKey key, int64_t targetNs) override;
    // Changes the selected tracks only; selection.startNs belongs to prepare()
    // and seek(). The key must carry the new trackRevision, and the applied
    // selection is published as SelectCompleted before any packet of the new
    // revision: the change takes effect at the next packet boundary.
    bool select(AttemptKey key, IoSelection selection) override;

    std::optional<IoEvent> pollControl() override;
    std::optional<IoPacket> pollPacket(StreamKind kind) override;

    void cancel(AttemptKey key) noexcept override;
    void close(AttemptKey key) noexcept override;

    // Bounded proof that the worker released the attempt's resources, and that
    // close() was acknowledged exactly once for that key.
    bool waitClosed(AttemptKey key, std::chrono::milliseconds timeout);
    bool closed(AttemptKey key) const;
    Stats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
