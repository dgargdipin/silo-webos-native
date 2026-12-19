#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "player/demuxer.hpp"
#include "player/media_io_worker.hpp"
#include "player/pipeline_adapter.hpp" // SwitchReprimeWindow

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

using namespace std::chrono_literals;

namespace {

player::AttemptKey makeKey(uint64_t session, uint64_t segment, uint64_t trackRevision = 0) {
    player::AttemptKey key;
    key.session = session;
    key.segment = segment;
    key.trackRevision = trackRevision;
    return key;
}

// read == pushed + subtitle cues + filtered + refused + failed: a read packet is
// never silently dropped, whether it was converted, handed to the subtitle lane,
// filtered out, refused or failed.
bool accountingBalances(const player::MediaIoWorker::Stats& stats) {
    return stats.packetsRead == stats.packetsPushed + stats.subtitlePacketsPushed +
                                  stats.packetsFiltered + stats.packetsRefused +
                                  stats.packetsFailed;
}

std::string fixture(const std::string& name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/" + name;
        if (std::filesystem::exists(candidate)) return candidate;
    }
    return {};
}

// Bounded poll: the worker publishes asynchronously, so a test waits with a
// deadline instead of guessing a sleep length.
bool waitFor(const std::function<bool()>& done, std::chrono::milliseconds timeout = 10000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (done()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
}

// Waits until `counter` stops growing (the producer is blocked on the handoff
// bound) and returns the value it stopped at.
uint64_t waitSettled(const std::function<uint64_t()>& counter,
                     std::chrono::milliseconds quiet = 50ms,
                     std::chrono::milliseconds timeout = 10000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    uint64_t value = counter();
    auto changedAt = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < deadline) {
        const uint64_t now = counter();
        if (now != value) {
            value = now;
            changedAt = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - changedAt >= quiet) {
            return value;
        }
        std::this_thread::sleep_for(1ms);
    }
    return value;
}

struct Drained {
    std::vector<player::IoPacket> packets;
    std::vector<player::IoEvent> events;
};

// Drains packets and control evidence until `terminal` arrives (or another
// terminal event ends the attempt, or the deadline expires).
bool drainUntil(player::MediaIoWorker& worker, player::IoEvent::Kind terminal, Drained& out,
                std::chrono::milliseconds timeout = 10000ms) {
    return waitFor(
        [&] {
            while (auto packet = worker.pollPacket(player::StreamKind::Video))
                out.packets.push_back(std::move(*packet));
            while (auto packet = worker.pollPacket(player::StreamKind::Audio))
                out.packets.push_back(std::move(*packet));
            while (auto event = worker.pollControl()) {
                const bool match = event->kind == terminal;
                out.events.push_back(std::move(*event));
                if (match) return true;
                const player::IoEvent::Kind kind = out.events.back().kind;
                if (kind == player::IoEvent::Kind::Failed ||
                    kind == player::IoEvent::Kind::Cancelled)
                    return true; // the attempt ended: `terminal` can no longer arrive
            }
            return false;
        },
        timeout);
}

std::optional<player::IoEvent> waitEvent(player::MediaIoWorker& worker,
                                         player::IoEvent::Kind kind, Drained& out,
                                         std::chrono::milliseconds timeout = 10000ms) {
    drainUntil(worker, kind, out, timeout);
    for (const player::IoEvent& event : out.events)
        if (event.kind == kind) return event;
    return std::nullopt;
}

std::optional<player::IoEvent> waitControl(player::MediaIoWorker& worker,
                                           player::IoEvent::Kind kind, Drained& out,
                                           std::chrono::milliseconds timeout = 10000ms) {
    // Control-only wait for the tests that must not drain packets: a full
    // packet lane is what keeps the producer blocked there.
    std::optional<player::IoEvent> found;
    waitFor(
        [&] {
            while (auto event = worker.pollControl()) {
                const bool match = event->kind == kind;
                out.events.push_back(std::move(*event));
                if (match) {
                    found = out.events.back();
                    return true;
                }
                const player::IoEvent::Kind seen = out.events.back().kind;
                if (seen == player::IoEvent::Kind::Failed || seen == player::IoEvent::Kind::Cancelled)
                    return true;
            }
            return false;
        },
        timeout);
    return found;
}

bool reachedKind(const Drained& drained, player::IoEvent::Kind kind) {
    return std::any_of(drained.events.begin(), drained.events.end(),
                       [&](const player::IoEvent& event) { return event.kind == kind; });
}

bool hasStartCode(const std::string& data) {
    return (data.size() >= 4 && data.compare(0, 4, std::string("\x00\x00\x00\x01", 4)) == 0) ||
           (data.size() >= 3 && data.compare(0, 3, std::string("\x00\x00\x01", 3)) == 0);
}

int firstStreamOf(const player::OpenedMedia& media, player::StreamKind kind) {
    for (const player::StreamInfo& info : media.streams)
        if (info.kind == kind) return info.index;
    return -1;
}

// Inventory of the fixture, published before any packet by open().
struct Opened {
    player::IoEvent event;
    int video = -1;
    int audio = -1;
    int subtitle = -1;
};

std::optional<Opened> openFixture(player::MediaIoWorker& worker, const player::AttemptKey& key,
                                  const std::string& path, Drained& drained) {
    if (!worker.open(key, path)) return std::nullopt;
    auto event = waitEvent(worker, player::IoEvent::Kind::Opened, drained);
    if (!event || !event->inventory) return std::nullopt;
    Opened out;
    out.video = firstStreamOf(*event->inventory, player::StreamKind::Video);
    out.audio = firstStreamOf(*event->inventory, player::StreamKind::Audio);
    out.subtitle = firstStreamOf(*event->inventory, player::StreamKind::Subtitle);
    out.event = std::move(*event);
    return out;
}

} // namespace

TEST_CASE("m3 media worker open publishes the probe inventory") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(1, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    CHECK(opened->event.key == key);

    const player::OpenedMedia& media = *opened->event.inventory;
    CHECK(media.durationNs > 0);
    int videoCount = 0, audioCount = 0, subtitleCount = 0;
    std::string videoCodec;
    for (const player::StreamInfo& info : media.streams) {
        if (info.kind == player::StreamKind::Video) {
            ++videoCount;
            videoCodec = info.codecName;
        } else if (info.kind == player::StreamKind::Audio) {
            ++audioCount;
        } else if (info.kind == player::StreamKind::Subtitle) {
            ++subtitleCount;
        }
    }
    CHECK(videoCount == 1);
    CHECK(videoCodec == "h264");
    CHECK(audioCount >= 2);
    CHECK(subtitleCount >= 1);

    // Opening is inventory, not playback: nothing is read before prepare().
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Audio).has_value());
    CHECK_FALSE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));
    // A local path proves no HTTP resource identity: the field stays empty
    // instead of being filled with something that was never validated.
    CHECK(media.resourceIdentity.empty());

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker pushes only the selected streams in decode order") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(2, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    REQUIRE(opened->audio >= 0);

    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    REQUIRE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));

    int video = 0, audio = 0, filteredOut = 0;
    bool selectedOnly = true, ordered = true, payloadStable = true, annexB = true;
    int64_t lastVideoDts = 0, lastAudioDts = 0;
    bool haveVideoDts = false, haveAudioDts = false;
    uint64_t lastVideoSeq = 0, lastAudioSeq = 0;
    bool seqOrdered = true;
    for (const player::IoPacket& packet : drained.packets) {
        if (packet.key != key) selectedOnly = false;
        if (!packet.packet.data || packet.packet.data->empty()) payloadStable = false;
        if (packet.packet.kind == player::StreamKind::Video) {
            ++video;
            // Decode order per stream: the handoff lanes are drained
            // independently, so only a stream's own sequence is monotonic.
            if (packet.packet.seq <= lastVideoSeq) seqOrdered = false;
            lastVideoSeq = packet.packet.seq;
            if (packet.packet.streamIndex != opened->video) selectedOnly = false;
            if (packet.packet.hasDts) {
                if (haveVideoDts && packet.packet.dtsNs < lastVideoDts) ordered = false;
                lastVideoDts = packet.packet.dtsNs;
                haveVideoDts = true;
            }
            // Video is converted to Annex-B on the worker thread.
            if (!hasStartCode(*packet.packet.data)) annexB = false;
        } else if (packet.packet.kind == player::StreamKind::Audio) {
            ++audio;
            if (packet.packet.seq <= lastAudioSeq) seqOrdered = false;
            lastAudioSeq = packet.packet.seq;
            if (packet.packet.streamIndex != opened->audio) selectedOnly = false;
            if (packet.packet.hasDts) {
                if (haveAudioDts && packet.packet.dtsNs < lastAudioDts) ordered = false;
                lastAudioDts = packet.packet.dtsNs;
                haveAudioDts = true;
            }
        } else {
            filteredOut++;
        }
    }
    CHECK(selectedOnly);
    CHECK(seqOrdered);
    CHECK(payloadStable);
    CHECK(ordered);
    CHECK(annexB);
    CHECK(video > 0);
    CHECK(audio > 0);
    CHECK(filteredOut == 0); // nothing but selected video/audio crosses the handoff

    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsPushed == drained.packets.size());
    CHECK(stats.packetsConverted == static_cast<uint64_t>(video));
    CHECK(stats.packetsRefused == 0);
    CHECK(stats.packetsFiltered > 0); // the second audio track and the subtitle track
    CHECK(stats.packetsFailed == 0);
    CHECK(accountingBalances(stats));
    CHECK(stats.bytesPushed > 0);

    // The watermark is the last packet the producer pushed, and EOF comes
    // after every one of them.
    const uint64_t lastSeq = std::max(lastVideoSeq, lastAudioSeq);
    for (const player::IoEvent& event : drained.events) {
        if (event.kind != player::IoEvent::Kind::EndOfInput) continue;
        CHECK(event.key == key);
        CHECK(event.lastSequence == lastSeq);
    }
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker hands off the demuxed payloads unchanged") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(3, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    REQUIRE(opened->audio >= 0);

    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    REQUIRE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));

    // Reference: the same file read by a plain demuxer. Audio is not converted,
    // so its bytes must be identical; video carries the same timestamps/flags
    // and only Annex-B framing is added on top of the demuxed bytes. The
    // handoff lanes are drained independently, so the comparison is per stream.
    player::Demuxer reference;
    std::string error;
    REQUIRE(reference.open(path, error));
    std::vector<player::Packet> referenceVideo;
    std::vector<player::Packet> referenceAudio;
    player::Packet packet;
    while (reference.readNext(packet)) {
        if (packet.streamIndex == opened->video) referenceVideo.push_back(packet);
        if (packet.streamIndex == opened->audio) referenceAudio.push_back(packet);
    }
    CHECK(reference.eof());

    std::vector<player::IoPacket> videoPackets;
    std::vector<player::IoPacket> audioPackets;
    for (const player::IoPacket& handed : drained.packets) {
        CHECK(handed.key == key);
        if (handed.packet.streamIndex == opened->video) videoPackets.push_back(handed);
        if (handed.packet.streamIndex == opened->audio) audioPackets.push_back(handed);
    }
    REQUIRE(referenceVideo.size() == videoPackets.size());
    REQUIRE(referenceAudio.size() == audioPackets.size());
    REQUIRE_FALSE(videoPackets.empty());
    REQUIRE_FALSE(audioPackets.empty());

    bool identity = true;
    for (size_t i = 0; i < videoPackets.size(); ++i) {
        const player::Packet& expected = referenceVideo[i];
        const player::Packet& actual = videoPackets[i].packet;
        if (actual.kind != expected.kind || actual.streamIndex != expected.streamIndex) identity = false;
        if (actual.ptsNs != expected.ptsNs || actual.dtsNs != expected.dtsNs) identity = false;
        if (actual.hasPts != expected.hasPts || actual.hasDts != expected.hasDts) identity = false;
        if (actual.keyFrame != expected.keyFrame) identity = false;
        if (!actual.data || !expected.data) {
            identity = false;
            continue;
        }
        if (actual.size() < expected.size()) identity = false; // Annex-B never shrinks
        if (!hasStartCode(*actual.data)) identity = false;
    }
    for (size_t i = 0; i < audioPackets.size(); ++i) {
        const player::Packet& expected = referenceAudio[i];
        const player::Packet& actual = audioPackets[i].packet;
        if (actual.kind != expected.kind || actual.streamIndex != expected.streamIndex) identity = false;
        if (actual.ptsNs != expected.ptsNs || actual.dtsNs != expected.dtsNs) identity = false;
        if (actual.hasPts != expected.hasPts || actual.hasDts != expected.hasDts) identity = false;
        if (actual.keyFrame != expected.keyFrame) identity = false;
        if (!actual.data || !expected.data) {
            identity = false;
            continue;
        }
        if (*actual.data != *expected.data) identity = false;
    }
    CHECK(identity);
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker publishes eof only after the last pushed packet") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 2; // a bounded window keeps packets in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(4, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitControl(worker, player::IoEvent::Kind::Prepared, drained).has_value());

    // The producer stops at the handoff bound while the source still has
    // media, and nothing is drained from here: no terminal evidence may appear.
    const uint64_t pushedWhileBlocked = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedWhileBlocked > 0);
    CHECK(pushedWhileBlocked <= 2 * config.limits.maxPackets);
    int prematureTerminals = 0;
    waitFor(
        [&] {
            while (auto event = worker.pollControl()) {
                if (event->kind == player::IoEvent::Kind::EndOfInput ||
                    event->kind == player::IoEvent::Kind::Failed)
                    ++prematureTerminals;
                drained.events.push_back(std::move(*event));
            }
            return false; // poll for the whole window
        },
        100ms);
    CHECK(prematureTerminals == 0);

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsPushed > pushedWhileBlocked);
    uint64_t lastSeq = 0;
    for (const player::IoPacket& packet : drained.packets)
        if (packet.packet.seq > lastSeq) lastSeq = packet.packet.seq;
    for (const player::IoEvent& event : drained.events)
        if (event.kind == player::IoEvent::Kind::EndOfInput)
            CHECK(event.lastSequence == lastSeq);
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker cancel wakes a blocked producer and reports cancelled") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 1; // one packet per lane, then the producer blocks
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(5, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    // Nothing is consumed from here on: the producer reaches the lane bound
    // and blocks inside pushPacket.
    const uint64_t pushedWhileBlocked = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedWhileBlocked > 0);
    CHECK(pushedWhileBlocked <= 2 * config.limits.maxPackets);

    const auto start = std::chrono::steady_clock::now();
    worker.cancel(key);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK_MESSAGE(elapsed < 250ms,
                  "cancel took " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                                 << " ms");

    // Cancelled, never Completed: no EndOfInput and no Failed for this attempt.
    Drained after;
    const bool terminated = drainUntil(worker, player::IoEvent::Kind::Cancelled, after, 10000ms);
    REQUIRE(terminated);
    CHECK(reachedKind(after, player::IoEvent::Kind::Cancelled));
    CHECK_FALSE(reachedKind(after, player::IoEvent::Kind::EndOfInput));
    CHECK_FALSE(reachedKind(after, player::IoEvent::Kind::Failed));
    bool reasonPresent = false;
    for (const player::IoEvent& event : after.events)
        if (event.kind == player::IoEvent::Kind::Cancelled) {
            CHECK(event.key == key);
            reasonPresent = !event.error.empty();
        }
    CHECK(reasonPresent);
    // A cancelled attempt accepts no further work.
    CHECK_FALSE(worker.prepare(key, selection));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker drops a superseded attempt on both boundaries") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 4; // the first attempt owns media in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey first = makeKey(6, 1);
    Drained drained;
    const auto opened = openFixture(worker, first, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(first, selection));
    // Nothing is consumed: the first attempt reaches its lane bound with media
    // still in flight when the second attempt replaces it.
    const uint64_t pushedBefore = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedBefore > 0);
    CHECK(pushedBefore <= 2 * config.limits.maxPackets);

    // A second attempt replaces the first before any of its packets are
    // consumed, so the lanes still hold media that must never be delivered
    // as the new attempt's.
    const player::AttemptKey second = makeKey(7, 1);
    REQUIRE(worker.open(second, path));
    CHECK_FALSE(worker.prepare(first, selection)); // stale key: refused at admission
    Drained next;
    const auto reopened = waitEvent(worker, player::IoEvent::Kind::Opened, next);
    REQUIRE(reopened.has_value());
    CHECK(reopened->key == second);
    for (const player::IoEvent& event : next.events) CHECK(event.key == second);

    REQUIRE(worker.prepare(second, selection));
    Drained rest;
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, rest));
    int firstDelivered = 0;
    for (const player::IoPacket& packet : rest.packets)
        if (packet.key != second) ++firstDelivered;
    for (const player::IoEvent& event : rest.events)
        if (event.key != second) ++firstDelivered;
    CHECK(firstDelivered == 0);
    CHECK_FALSE(reachedKind(rest, player::IoEvent::Kind::Failed));
    CHECK_FALSE(reachedKind(rest, player::IoEvent::Kind::Cancelled));
    CHECK(rest.packets.size() > 0);
    worker.close(second);
    CHECK(worker.waitClosed(second, 10000ms));
}

TEST_CASE("m3 media worker acknowledges close exactly once") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(7, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitFor([&] { return worker.stats().packetsPushed >= 1; }));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
    CHECK(worker.closed(key));
    // Idempotent: a second close neither hangs nor produces a second Closed.
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));

    Drained closed;
    REQUIRE(waitEvent(worker, player::IoEvent::Kind::Closed, closed).has_value());
    int closedEvents = 0;
    for (const player::IoEvent& event : closed.events) {
        if (event.kind != player::IoEvent::Kind::Closed) continue;
        ++closedEvents;
        CHECK(event.key == key);
        CHECK_FALSE(event.error.empty());
    }
    CHECK(closedEvents == 1);
    CHECK_FALSE(reachedKind(closed, player::IoEvent::Kind::Failed));

    // Nothing follows the single acknowledgement: no second Closed and no
    // failure reported after the attempt was reclaimed.
    int laterTerminals = 0;
    waitFor(
        [&] {
            while (auto event = worker.pollControl())
                if (event->kind != player::IoEvent::Kind::Opened &&
                    event->kind != player::IoEvent::Kind::Prepared &&
                    event->kind != player::IoEvent::Kind::SeekCompleted)
                    ++laterTerminals;
            return false; // poll for the whole window
        },
        100ms);
    CHECK(laterTerminals == 0);

    // Reclamation is real: the worker serves the next attempt afterwards.
    const player::AttemptKey next = makeKey(12, 1);
    Drained reopened;
    const auto reopenedMedia = openFixture(worker, next, path, reopened);
    REQUIRE(reopenedMedia.has_value());
    CHECK(reopenedMedia->event.key == next);
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker reports an unopenable resource as failed") {
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(8, 1);
    const std::string missing = fixture("spike-clear.mkv") + ".missing";
    REQUIRE(worker.open(key, missing));
    Drained drained;
    const auto failed = waitEvent(worker, player::IoEvent::Kind::Failed, drained);
    REQUIRE(failed.has_value());
    CHECK(failed->key == key);
    CHECK_FALSE(failed->error.empty());
    // A resource name can carry credentials: the evidence names the failure,
    // never the resource.
    CHECK(failed->error.find(".missing") == std::string::npos);
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker refuses a selection whose stream kind is wrong") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(9, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->audio >= 0);
    player::IoSelection selection;
    selection.video = opened->audio; // an audio stream is not the video track
    REQUIRE(worker.prepare(key, selection));
    const auto failed = waitEvent(worker, player::IoEvent::Kind::Failed, drained);
    REQUIRE(failed.has_value());
    CHECK(failed->error.find("not a video stream") != std::string::npos);
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK(worker.stats().packetsPushed == 0);
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker reports a conversion failure instead of passing it through") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.failConversion = true; // a well-formed fixture cannot fail conversion on demand
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(10, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::Failed, drained));
    REQUIRE(reachedKind(drained, player::IoEvent::Kind::Failed));
    bool reasonPresent = false;
    for (const player::IoEvent& event : drained.events)
        if (event.kind == player::IoEvent::Kind::Failed) {
            CHECK(event.key == key);
            reasonPresent = event.error.find("conversion") != std::string::npos;
        }
    CHECK(reasonPresent);
    // Never a pass-through: no video packet was handed off as if converted.
    bool noVideo = true;
    for (const player::IoPacket& packet : drained.packets)
        if (packet.packet.kind == player::StreamKind::Video) noVideo = false;
    CHECK(noVideo);
    CHECK(worker.stats().packetsConverted == 0);
    // The packet that failed conversion was read and is accounted for.
    CHECK(worker.stats().packetsFailed == 1);
    CHECK(accountingBalances(worker.stats()));
    CHECK_FALSE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

#endif // SILO_HAVE_FFMPEG

TEST_CASE("m3 media worker admits a seek only with a new segment") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(20, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    // Consume the first segment completely, so everything that follows belongs
    // to the seek and nothing else.
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    const int64_t target = opened->event.inventory->durationNs / 2;
    REQUIRE(target > 0);

    // A seek that repeats the attempt's identity describes no new segment, and
    // an older segment or another session is not this attempt.
    CHECK_FALSE(worker.seek(key, 0));
    CHECK_FALSE(worker.seek(makeKey(20, 0), 0));
    CHECK_FALSE(worker.seek(makeKey(21, 2), 0));

    // The seek that carries the new segment is admitted, and every packet and
    // event it produces carries that identity.
    const player::AttemptKey next = makeKey(20, 2);
    REQUIRE(worker.seek(next, target));
    Drained after;
    const auto completed = waitControl(worker, player::IoEvent::Kind::SeekCompleted, after);
    REQUIRE(completed.has_value());
    CHECK(completed->key == next);
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, after));
    int stalePackets = 0, staleEvents = 0;
    for (const player::IoPacket& packet : after.packets)
        if (packet.key != next) ++stalePackets;
    for (const player::IoEvent& event : after.events)
        if (event.key != next) ++staleEvents;
    CHECK(stalePackets == 0);
    CHECK(staleEvents == 0);
    CHECK_FALSE(after.packets.empty());
    CHECK(accountingBalances(worker.stats()));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker drops the segment it left, including its queued eof") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 4; // the previous segment owns media in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(22, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    const uint64_t pushedBefore = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedBefore > 0);
    CHECK(pushedBefore <= 2 * config.limits.maxPackets);

    // The seek arrives with the previous segment's media still queued: that
    // media belongs to the segment the viewer left and is never delivered.
    const player::AttemptKey next = makeKey(22, 2);
    REQUIRE(worker.seek(next, opened->event.inventory->durationNs / 2));
    Drained after;
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, after));
    int stale = 0;
    for (const player::IoPacket& packet : after.packets)
        if (packet.key != next) ++stale;
    for (const player::IoEvent& event : after.events)
        if (event.key != next) ++stale;
    CHECK(stale == 0);
    CHECK(reachedKind(after, player::IoEvent::Kind::SeekCompleted));
    CHECK_FALSE(after.packets.empty());
    CHECK(accountingBalances(worker.stats()));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker completes a seek while the packet lane stays full") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 1; // one packet per lane, then the producer blocks
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(23, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    const uint64_t pushedWhileBlocked = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedWhileBlocked > 0);
    CHECK(pushedWhileBlocked <= 2 * config.limits.maxPackets);

    // The audit's deadlock probe: the producer is parked inside pushPacket, so
    // the seek completion can only arrive if the identity advance wakes it. No
    // media is consumed here, so the lane stays full.
    const player::AttemptKey next = makeKey(23, 2);
    REQUIRE(worker.seek(next, opened->event.inventory->durationNs / 2));
    const auto completed = waitControl(worker, player::IoEvent::Kind::SeekCompleted, drained, 5000ms);
    REQUIRE_MESSAGE(completed.has_value(), "seek was admitted but never completed");
    CHECK(completed->key == next);
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker publishes a selection and keeps the selected subtitle") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 2; // the previous revision owns media in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(24, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitControl(worker, player::IoEvent::Kind::Prepared, drained).has_value());
    REQUIRE(waitSettled([&] { return worker.stats().packetsPushed; }) > 0);

    // A selection carries the new track revision; repeating the current one
    // describes no change and is refused.
    player::IoSelection withSubtitle = selection;
    withSubtitle.subtitle = opened->subtitle;
    CHECK_FALSE(worker.select(key, withSubtitle));
    const player::AttemptKey next = makeKey(24, 1, 1);
    REQUIRE(worker.select(next, withSubtitle));

    Drained after;
    const auto completed = waitControl(worker, player::IoEvent::Kind::SelectCompleted, after);
    REQUIRE(completed.has_value());
    CHECK(completed->key == next);
    // The selected subtitle is positive evidence, not a validation that is then
    // silently filtered: subtitle cues are produced where they are rendered.
    CHECK(completed->selection.subtitle == opened->subtitle);
    CHECK(completed->selection.video == opened->video);

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, after));
    int stale = 0;
    bool subtitlePacket = false;
    for (const player::IoPacket& packet : after.packets) {
        if (packet.key != next) ++stale;
        if (packet.packet.kind == player::StreamKind::Subtitle) subtitlePacket = true;
    }
    for (const player::IoEvent& event : after.events)
        if (event.key != next) ++stale;
    CHECK(stale == 0);
    CHECK_FALSE(subtitlePacket);
    CHECK_FALSE(after.packets.empty());
    CHECK(worker.stats().packetsFiltered > 0); // the subtitle stream is counted, not lost
    CHECK(accountingBalances(worker.stats()));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker acknowledges a close after the superseding attempt opened") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 1; // attempt A parks inside pushPacket
    player::MediaIoWorker worker(config);
    const player::AttemptKey first = makeKey(25, 1);
    Drained drained;
    const auto opened = openFixture(worker, first, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(first, selection));

    // A's producer is genuinely in flight (parked on the full lane), and its
    // reclamation has not been requested yet.
    REQUIRE(waitSettled([&] { return worker.stats().packetsPushed; }) > 0);
    CHECK_FALSE(worker.closed(first));

    // The audit's sequence: close A, open B, and A's reclamation must still be
    // acknowledged for A instead of being lost with the replacement.
    worker.close(first);
    const player::AttemptKey second = makeKey(26, 1);
    REQUIRE(worker.open(second, path));
    Drained next;
    const auto reopened = waitEvent(worker, player::IoEvent::Kind::Opened, next);
    REQUIRE(reopened.has_value());
    CHECK(reopened->key == second);

    CHECK(worker.waitClosed(first, 10000ms));
    CHECK(worker.closed(first));
    CHECK_FALSE(worker.closed(second));
    // Nothing of A is retrievable after its close was acknowledged.
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Audio).has_value());

    // B is unaffected: it is still the current attempt and can be closed.
    worker.close(second);
    CHECK(worker.waitClosed(second, 10000ms));
}

TEST_CASE("m3 media worker retrieves no packet after close") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(27, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitFor([&] { return worker.stats().packetsPushed >= 1; }));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
    // Queued delivery is invalidated with the close: nothing is retrievable.
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Audio).has_value());
    // Reclamation is published as evidence, and only once.
    Drained closed;
    REQUIRE(waitControl(worker, player::IoEvent::Kind::Closed, closed).has_value());
    int closings = 0;
    for (const player::IoEvent& event : closed.events)
        if (event.kind == player::IoEvent::Kind::Closed) ++closings;
    CHECK(closings == 1);
}

TEST_CASE("m3 media worker settles a cancel after a failed open") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey failed = makeKey(28, 1);
    REQUIRE(worker.open(failed, path + ".missing"));
    Drained drained;
    REQUIRE(waitEvent(worker, player::IoEvent::Kind::Failed, drained).has_value());

    // Cancellation of an already failed attempt settles once: Failed is the
    // attempt's terminal evidence, and no wait predicate stays true (a
    // continuously true predicate spins a core for the process's lifetime and
    // starves the command loop).
    worker.cancel(failed);
    const auto start = std::chrono::steady_clock::now();
    worker.close(failed);
    CHECK(worker.waitClosed(failed, 5000ms));

    // Liveness: the worker is reusable immediately, so this bounded work
    // completes instead of waiting behind a busy thread.
    const player::AttemptKey next = makeKey(29, 1);
    Drained reopened;
    const auto opened = openFixture(worker, next, path, reopened);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(next, selection));
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, reopened));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK_MESSAGE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 10000,
                  "a cancelled failed attempt blocked the worker");
    // No cancellation evidence was invented for the failed attempt.
    CHECK_FALSE(reachedKind(reopened, player::IoEvent::Kind::Cancelled));
    CHECK(reachedKind(drained, player::IoEvent::Kind::Failed));
}

TEST_CASE("m3 media worker accounts an oversized packet instead of hanging") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxBytes = 512; // smaller than any video packet of the fixture
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(30, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::Failed, drained));
    bool budgetReason = false;
    for (const player::IoEvent& event : drained.events)
        if (event.kind == player::IoEvent::Kind::Failed)
            budgetReason = event.error.find("byte budget") != std::string::npos;
    CHECK(budgetReason);
    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsFailed == 1);
    CHECK(accountingBalances(stats));
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

namespace {

// Drains the A/V lanes the way the playback core does, so a producer parked on
// a full lane keeps reading and the subtitle lane is actually filled. Collected
// A/V sequences are kept so a test can prove nothing was flushed.
bool drainAvUntil(player::MediaIoWorker& worker, const std::function<bool()>& done,
                  std::vector<uint64_t>& avSequences,
                  std::chrono::milliseconds timeout = 10000ms) {
    return waitFor(
        [&] {
            while (auto packet = worker.pollPacket(player::StreamKind::Video))
                avSequences.push_back(packet->packet.seq);
            while (auto packet = worker.pollPacket(player::StreamKind::Audio))
                avSequences.push_back(packet->packet.seq);
            return done();
        },
        timeout);
}

// Collects the cues the subtitle lane delivered, draining A/V so the producer
// is never parked.
struct SubtitleRun {
    std::vector<player::IoSubtitlePacket> cues;
    std::vector<uint64_t> avSequences;
};

bool collectSubtitles(player::MediaIoWorker& worker, SubtitleRun& run,
                      const std::function<bool()>& done, std::chrono::milliseconds timeout = 10000ms) {
    const auto drain = [&] {
        while (auto cue = worker.pollSubtitlePacket()) run.cues.push_back(std::move(*cue));
        while (auto packet = worker.pollPacket(player::StreamKind::Video))
            run.avSequences.push_back(packet->packet.seq);
        while (auto packet = worker.pollPacket(player::StreamKind::Audio))
            run.avSequences.push_back(packet->packet.seq);
    };
    const bool reached = waitFor(
        [&] {
            drain();
            return done();
        },
        timeout);
    // End of input is published after the last push, but the each-lane polls are
    // separate: one final pass collects what arrived between them.
    drain();
    return reached;
}

} // namespace

TEST_CASE("m4 media worker extracts the selected subtitle into a lane of its own") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(40, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    // A subtitle-only selection: no A/V identity change, so no lane is flushed.
    REQUIRE(worker.selectSubtitle(key, opened->subtitle));
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    // The A/V prepare carries subtitle -1 and still must not disable the chosen
    // track: subtitles belong to selectSubtitle() alone.
    CHECK(worker.subtitleState().streamIndex == opened->subtitle);
    const player::SubtitleIoState state = worker.subtitleState();
    CHECK(state.streamIndex == opened->subtitle);
    CHECK(state.key.session == key.session);
    CHECK(state.key.segment == key.segment);
    CHECK(state.key.revision > 0);

    SubtitleRun run;
    const bool settled =
        collectSubtitles(worker, run, [&] { return worker.subtitleState().endOfInput; });
    const player::SubtitleIoState ioState = worker.subtitleState();
    const player::MediaIoWorker::Stats dbg = worker.stats();
    const bool enough = settled && run.cues.size() >= 2;
    REQUIRE_MESSAGE(enough,
                    "cues=" << run.cues.size() << " settle=" << settled << " subStream="
                            << ioState.streamIndex << " subSeq=" << ioState.lastSequence
                            << " subDropped=" << ioState.dropped << " pushed=" << dbg.packetsPushed
                            << " filtered=" << dbg.packetsFiltered
                            << " refused=" << dbg.packetsRefused
                            << " failed=" << dbg.packetsFailed << " read=" << dbg.packetsRead);
    for (const player::IoSubtitlePacket& cue : run.cues) {
        CHECK(cue.key == worker.subtitleState().key);
        CHECK(cue.packet.kind == player::StreamKind::Subtitle);
        CHECK(cue.packet.streamIndex == opened->subtitle);
        CHECK(cue.packet.data != nullptr);
        CHECK_FALSE(cue.packet.data->empty());
    }
    // The lane has its own sequence space, starting at 1 for the attempt.
    CHECK(run.cues.front().packet.seq == 1);
    CHECK(run.cues.front().packet.seq < run.cues.back().packet.seq);

    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.subtitlePacketsPushed == run.cues.size());
    CHECK(stats.subtitleDropped == 0);
    CHECK(stats.packetsPushed > 0); // video/audio still crossed the handoff
    CHECK(accountingBalances(stats));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m4 media worker subtitle selection does not flush video") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 4; // a small window keeps packets in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(41, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    // The selection is admitted while video/audio is queued: the healthy A/V
    // packets in flight must survive, so no A/V identity is invalidated.
    REQUIRE(worker.selectSubtitle(key, opened->subtitle));
    REQUIRE(worker.prepare(key, selection));
    const uint64_t buffered = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(buffered > 0);
    CHECK(worker.subtitleState().key.revision > 0);

    // Every packet pushed for this attempt must still be retrievable: a
    // revision advance would have discarded what was buffered before it, so
    // the count would fall short of the producer's own record.
    std::vector<uint64_t> avSequences;
    REQUIRE(drainAvUntil(worker, [&] { return worker.subtitleState().endOfInput; }, avSequences));
    // End of input is published after the last push, so this final pass is exact.
    while (auto packet = worker.pollPacket(player::StreamKind::Video))
        avSequences.push_back(packet->packet.seq);
    while (auto packet = worker.pollPacket(player::StreamKind::Audio))
        avSequences.push_back(packet->packet.seq);

    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(avSequences.size() == stats.packetsPushed);
    std::sort(avSequences.begin(), avSequences.end());
    bool contiguous = !avSequences.empty() && avSequences.front() == 1;
    for (size_t i = 1; i < avSequences.size(); ++i)
        if (avSequences[i] != avSequences[i - 1] + 1) contiguous = false;
    CHECK(contiguous);

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m4 media worker subtitle pressure cannot stall A/V") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.subtitleCapacity = 1; // one cue of slack, then the lane starts dropping
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(42, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.selectSubtitle(key, opened->subtitle));
    REQUIRE(worker.prepare(key, selection));

    // Nothing polls the subtitle lane: the A/V media must still reach its end.
    std::vector<uint64_t> avSequences;
    REQUIRE(drainAvUntil(worker, [&] { return worker.subtitleState().endOfInput; }, avSequences,
                         15000ms));
    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsPushed > 0);
    CHECK(stats.packetsFailed == 0);
    CHECK(stats.packetsRefused == 0);
    CHECK(stats.packetsConverted > 0);
    CHECK(accountingBalances(stats));
    // The dropped cues are counted, not silently lost.
    CHECK(worker.subtitleState().dropped > 0);
    CHECK(stats.subtitleDropped > 0);

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m4 media worker subtitle cues cannot satisfy the A/V eof watermark") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(43, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.selectSubtitle(key, opened->subtitle));
    REQUIRE(worker.prepare(key, selection));

    SubtitleRun run;
    std::optional<player::IoEvent> eof;
    REQUIRE(collectSubtitles(worker, run,
                             [&] {
                                 while (auto event = worker.pollControl()) {
                                     if (event->kind == player::IoEvent::Kind::EndOfInput)
                                         eof = event;
                                     drained.events.push_back(std::move(*event));
                                 }
                                 return eof.has_value();
                             }));
    REQUIRE(eof.has_value());
    REQUIRE_FALSE(run.cues.empty());

    // The watermark is the last *A/V* packet, even though cues were read after
    // it: cue sequence numbers belong to another lane and never raise it.
    uint64_t lastAv = 0;
    for (const uint64_t seq : run.avSequences) lastAv = std::max(lastAv, seq);
    CHECK(eof->lastSequence == lastAv);
    CHECK(worker.stats().subtitlePacketsPushed > 0);
    CHECK(worker.subtitleState().lastSequence == worker.stats().subtitlePacketsPushed);
    CHECK(worker.subtitleState().endOfInput);

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m4 media worker replays the cues it read before a subtitle was selected") {
    // subs-dense.mkv declares a -23 ms common origin (AAC preroll).
    // The authored first SubRip PTS is 500 ms, so its elapsed PTS is 523 ms.
    constexpr int64_t kDenseOriginNs = -23'000'000;
    constexpr int64_t kDenseFirstRawPtsNs = 500'000'000;
    constexpr int64_t kDenseFirstElapsedPtsNs = kDenseFirstRawPtsNs - kDenseOriginNs;
    const std::string path = fixture("subs-dense.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(44, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    // Playback starts with subtitles off, and the consumer takes the media: the
    // read loop is ahead of the picture, which is exactly the state the viewer's
    // track menu is opened in.
    REQUIRE(worker.prepare(key, selection));
    std::vector<uint64_t> avSequences;
    REQUIRE(drainAvUntil(worker, [&] { return worker.subtitleState().endOfInput; }, avSequences));
    const player::SubtitleIoState before = worker.subtitleState();
    CHECK(before.streamIndex == -1);
    CHECK(before.produced > 0);      // the demuxer produced the cues anyway
    CHECK(before.lastSequence == 0); // none was handed to a lane

    // Selecting now must not lose the cues the read loop already passed: the
    // first retained cue is due at 0.523 s elapsed, for 4.5 s.
    REQUIRE(worker.selectSubtitle(key, opened->subtitle));
    SubtitleRun run;
    REQUIRE(collectSubtitles(worker, run, [&] { return worker.subtitleState().endOfInput; }));
    REQUIRE(run.cues.size() >= 5);
    CHECK(run.cues.front().packet.hasPts);
    CHECK(run.cues.front().packet.ptsNs == kDenseFirstElapsedPtsNs);
    for (const player::IoSubtitlePacket& cue : run.cues) {
        CHECK(cue.key == worker.subtitleState().key);
        CHECK(cue.packet.streamIndex == opened->subtitle);
    }
    // Read order is kept: the replay is the window as it was read, not a set.
    for (size_t i = 1; i < run.cues.size(); ++i)
        CHECK(run.cues[i].packet.ptsNs > run.cues[i - 1].packet.ptsNs);
    // A replayed cue is not a second read: the produced count says what the
    // demuxer read, the lane count says what reached the consumer.
    CHECK(worker.subtitleState().produced == before.produced);
    CHECK(worker.subtitleState().lastSequence == run.cues.size());
    CHECK(accountingBalances(worker.stats()));

    // Re-selecting the same track rebuilds the same history from the window, so
    // the cue that is on screen is not lost between two selections.
    const uint64_t pushedOnce = worker.subtitleState().lastSequence;
    REQUIRE(worker.selectSubtitle(key, opened->subtitle));
    SubtitleRun again;
    REQUIRE(collectSubtitles(worker, again,
                             [&] {
                                 return worker.subtitleState().lastSequence > pushedOnce &&
                                        worker.subtitleState().endOfInput;
                             }));
    REQUIRE(again.cues.size() >= 5);
    CHECK(again.cues.front().packet.ptsNs == kDenseFirstElapsedPtsNs);
    CHECK(again.cues.front().key == worker.subtitleState().key);

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m4 media worker a seek drops the cues retained for the segment it left") {
    const std::string path = fixture("subs-dense.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(45, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    std::vector<uint64_t> avSequences;
    REQUIRE(drainAvUntil(worker, [&] { return worker.subtitleState().endOfInput; }, avSequences));
    const player::SubtitleIoState before = worker.subtitleState();
    CHECK(before.produced > 0);

    const player::AttemptKey next = makeKey(45, 2);
    REQUIRE(worker.seek(next, 30000000000));
    REQUIRE(waitFor([&] {
        while (auto event = worker.pollControl()) {
            if (event->kind == player::IoEvent::Kind::SeekCompleted && event->key == next) return true;
            if (event->kind == player::IoEvent::Kind::Failed) return true;
        }
        return false;
    }));
    // The retained window described the segment the seek left: every cue of it
    // is dropped as stale, so a selection can only offer what the new segment
    // reads.
    CHECK(worker.subtitleState().stale >= before.produced);
    REQUIRE(worker.selectSubtitle(next, opened->subtitle));
    SubtitleRun run;
    REQUIRE(collectSubtitles(worker, run,
                             [&] {
                                 return worker.subtitleState().lastSequence > 0 &&
                                        worker.subtitleState().endOfInput;
                             }));
    REQUIRE_FALSE(run.cues.empty());
    for (const player::IoSubtitlePacket& cue : run.cues) {
        CHECK(cue.key == worker.subtitleState().key);
        // Nothing from before the seek is delivered as the new segment's cue.
        CHECK(cue.packet.ptsNs >= 29000000000);
    }

    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker re-primes a switched audio track near the requested point") {
    const std::string path = fixture("dual-audio.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    Drained drained;
    const player::AttemptKey key = makeKey(31, 1);
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    REQUIRE(opened->audio >= 0);
    int secondAudio = -1;
    for (const player::StreamInfo& info : opened->event.inventory->streams)
        if (info.kind == player::StreamKind::Audio && info.index != opened->audio)
            secondAudio = info.index;
    REQUIRE(secondAudio >= 0);

    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));

    // The switch transaction as a controller posts it. The selection advances
    // the track revision; the reprime is posted only once that completed,
    // because the producer drops a queued command whose identity a later one
    // already left.
    player::AttemptKey selectKey = key;
    ++selectKey.trackRevision;
    player::IoSelection switched = selection;
    switched.audio = secondAudio;
    REQUIRE(worker.select(selectKey, switched));

    bool selectCompleted = false;
    const bool selected = waitFor([&] {
        while (auto packet = worker.pollPacket(player::StreamKind::Video))
            drained.packets.push_back(std::move(*packet));
        while (auto packet = worker.pollPacket(player::StreamKind::Audio))
            drained.packets.push_back(std::move(*packet));
        while (auto event = worker.pollControl()) {
            if (event->kind == player::IoEvent::Kind::SelectCompleted &&
                event->key == selectKey && event->selection.audio == secondAudio)
                selectCompleted = true;
            if (event->kind == player::IoEvent::Kind::Failed) return true;
            drained.events.push_back(std::move(*event));
        }
        return selectCompleted;
    });
    CHECK(selected);
    REQUIRE(selectCompleted);

    // Now the reprime: a new segment near the position the viewer is watching.
    player::AttemptKey reprimeKey = selectKey;
    ++reprimeKey.segment;
    const int64_t reprimeNs = 2000000000LL; // 2 s into the 60 s fixture
    REQUIRE(worker.seek(reprimeKey, reprimeNs));

    // Evidence the reprime produced, collected while the consumer keeps the
    // handoff moving (the worker reads on its own thread).
    bool reprimeCompleted = false, targetNearReprime = false;
    bool oldTrackAfterReprime = false;
    const bool settled = waitFor([&] {
        while (auto packet = worker.pollPacket(player::StreamKind::Video))
            drained.packets.push_back(std::move(*packet));
        while (auto packet = worker.pollPacket(player::StreamKind::Audio)) {
            if (packet->key == reprimeKey) {
                if (packet->packet.streamIndex == secondAudio) {
                    const int64_t at = packet->packet.hasPts ? packet->packet.ptsNs : -1;
                    const int64_t window = player::SwitchReprimeWindow::kNearWindowNs;
                    if (at >= reprimeNs - window && at <= reprimeNs + window)
                        targetNearReprime = true;
                } else {
                    oldTrackAfterReprime = true;
                }
            }
            drained.packets.push_back(std::move(*packet));
        }
        while (auto event = worker.pollControl()) {
            if (event->kind == player::IoEvent::Kind::SeekCompleted && event->key == reprimeKey)
                reprimeCompleted = true;
            if (event->kind == player::IoEvent::Kind::Failed) return true;
            drained.events.push_back(std::move(*event));
        }
        return reprimeCompleted && targetNearReprime;
    });

    CHECK(settled);
    CHECK(reprimeCompleted);
    // Target audio the producer handed off near the reprime point, carrying the
    // revision and segment the transaction posted.
    CHECK(targetNearReprime);
    // The superseded track is not read any more, so no packet of it belongs to
    // the new segment.
    CHECK_FALSE(oldTrackAfterReprime);
    // The ledger balances at every instant, including while a packet is in
    // flight, so this must not depend on where the snapshot lands.
    CHECK(accountingBalances(worker.stats()));

    // The close the controller owes after a switch names the attempt as it now
    // is (the reprime's segment and revision).
    worker.close(reprimeKey);
    CHECK(worker.waitClosed(reprimeKey, 10000ms));
}

namespace {

// Two attempts on one worker, the second one reading after it replaced the
// first. The first attempt is still reachable for its own close/cancel, which is
// exactly the ownership boundary: reclaiming or cancelling it must not touch the
// attempt that owns the source now.
struct Handover {
    player::AttemptKey first = makeKey(90, 1);
    player::AttemptKey second = makeKey(91, 1);
    Opened media;
    player::IoSelection selection;
    player::SubtitleKey subtitleKey;
    uint64_t cues = 0;
    uint64_t stale = 0;
    bool endOfInput = false;
};

void beginHandover(player::MediaIoWorker& worker, Handover& out, const std::string& path) {
    Drained drained;
    const auto opened = openFixture(worker, out.first, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    out.media = *opened;
    out.selection.video = opened->video;
    out.selection.audio = opened->audio;
    // The first attempt extracts the subtitle track, then the second takes over.
    REQUIRE(worker.selectSubtitle(out.first, opened->subtitle));
    REQUIRE(worker.prepare(out.first, out.selection));

    Drained next;
    REQUIRE(worker.open(out.second, path));
    REQUIRE(waitEvent(worker, player::IoEvent::Kind::Opened, next).has_value());
    REQUIRE(worker.selectSubtitle(out.second, opened->subtitle));
    REQUIRE(worker.prepare(out.second, out.selection));

    // The current attempt produced cues of its own before the first is touched.
    SubtitleRun run;
    REQUIRE(collectSubtitles(worker, run, [&] {
        return worker.subtitleState().lastSequence >= 1;
    }));
    REQUIRE_FALSE(run.cues.empty());
    const player::SubtitleIoState state = worker.subtitleState();
    out.subtitleKey = state.key;
    out.cues = state.lastSequence;
    out.stale = state.stale;
    out.endOfInput = state.endOfInput;
}

// The evidence a stale close/cancel must not rewrite.
void checkCurrentAttemptIntact(player::MediaIoWorker& worker, const Handover& h) {
    const player::SubtitleIoState state = worker.subtitleState();
    CAPTURE(state.key.session);
    CAPTURE(h.subtitleKey.session);
    CHECK(state.key == h.subtitleKey);   // the lane still belongs to it
    CHECK(state.stale == h.stale);       // none of its cues were discarded
    CHECK(state.lastSequence >= h.cues); // and it kept producing
}

} // namespace

TEST_CASE("only the owning attempt mutates the producer") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 8;
    player::MediaIoWorker worker(config);
    Handover h;
    beginHandover(worker, h, path);

    // Reclaiming the superseded attempt answers for that attempt only. The
    // worker reclaims between reads, so the successor's media keeps moving (and
    // is consumed here) while its close is awaited.
    worker.close(h.first);
    SubtitleRun after;
    const bool reclaimed = collectSubtitles(
        worker, after, [&] { return worker.closed(h.first) && !after.cues.empty(); });
    REQUIRE_MESSAGE(reclaimed, "the superseded attempt's close was never acknowledged");
    checkCurrentAttemptIntact(worker, h);
    // The current attempt still delivers, and every cue still carries its own
    // subtitle identity.
    REQUIRE_FALSE(after.cues.empty());
    CHECK(after.cues.front().key.session == h.second.session);
    for (const player::IoSubtitlePacket& cue : after.cues)
        CHECK(cue.key == worker.subtitleState().key);
    // And it still accepts its own work after that reclamation.
    CHECK(worker.selectSubtitle(h.second, h.media.subtitle));

    worker.close(h.second);
    CHECK(worker.waitClosed(h.second, 10000ms));
}

TEST_CASE("a superseded attempt's cancellation leaves the current one intact") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 8;
    player::MediaIoWorker worker(config);
    Handover h;
    beginHandover(worker, h, path);

    // The obsolete key is cancelled; the attempt that reads now is not.
    worker.cancel(h.first);
    checkCurrentAttemptIntact(worker, h);
    // No Cancelled evidence for the current attempt, and it still reads.
    Drained drained;
    SubtitleRun after;
    CHECK(collectSubtitles(worker, after, [&] { return !after.cues.empty(); }, 5000ms));
    REQUIRE_FALSE(after.cues.empty());
    CHECK(after.cues.front().key.session == h.second.session);
    CHECK_FALSE(reachedKind(drained, player::IoEvent::Kind::Cancelled));

    worker.close(h.second);
    CHECK(worker.waitClosed(h.second, 10000ms));
}
