#include <doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "player/io_handoff.hpp"

namespace {

using namespace std::chrono_literals;

player::AttemptKey makeKey(uint64_t session, uint64_t segment, uint64_t trackRevision = 0) {
    player::AttemptKey key;
    key.session = session;
    key.segment = segment;
    key.trackRevision = trackRevision;
    return key;
}

player::IoPacket makePacket(player::AttemptKey key, player::StreamKind kind, uint64_t seq,
                            size_t bytes = 8) {
    player::IoPacket out;
    out.key = key;
    out.packet.kind = kind;
    out.packet.streamIndex = kind == player::StreamKind::Video ? 0 : 1;
    out.packet.hasPts = true;
    out.packet.ptsNs = static_cast<int64_t>(seq) * 1000000;
    out.packet.dtsNs = out.packet.ptsNs;
    out.packet.data = std::make_shared<const std::string>(std::string(bytes, 'a' + (seq % 26)));
    out.packet.seq = seq;
    return out;
}

player::IoEvent makeEvent(player::AttemptKey key, player::IoEvent::Kind kind,
                          uint64_t lastSequence = 0) {
    player::IoEvent out;
    out.kind = kind;
    out.key = key;
    out.lastSequence = lastSequence;
    return out;
}

// Waits (yield-polled, bounded) for `flag` so a test never hangs forever when
// the behaviour under test regresses.
bool waitFlag(const std::atomic<bool>& flag, std::chrono::milliseconds timeout = 2000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!flag.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

uint64_t popSeq(player::IoHandoff& handoff, player::StreamKind kind) {
    auto pkt = handoff.pollPacket(kind);
    REQUIRE(pkt.has_value());
    return pkt->packet.seq;
}

} // namespace

TEST_CASE("m3 io handoff bounds packets and bytes") {
    player::QueueLimits limits;
    limits.maxPackets = 4;
    limits.maxBytes = 100;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(1, 1);
    handoff.beginAttempt(key);

    // Per-stream packet bound, independent per lane.
    for (uint64_t seq = 1; seq <= 4; ++seq)
        CHECK(handoff.pushPacket(makePacket(key, player::StreamKind::Video, seq, 10)));
    CHECK(handoff.buffered(player::StreamKind::Video) == 4);
    CHECK(handoff.bytes() == 40);
    // The audio lane has its own packet allowance inside the shared byte budget.
    for (uint64_t seq = 5; seq <= 8; ++seq)
        CHECK(handoff.pushPacket(makePacket(key, player::StreamKind::Audio, seq, 15)));
    CHECK(handoff.buffered(player::StreamKind::Audio) == 4);
    CHECK(handoff.bytes() == 100);

    // A packet larger than the whole budget can never be admitted: it is
    // refused instead of blocking the producer forever.
    player::IoHandoff::Stats accepted = handoff.stats();
    CHECK_FALSE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 9, 101)));
    CHECK(handoff.stats().rejected == accepted.rejected + 1);

    // Subtitles never cross this handoff (the worker delivers cues).
    CHECK_FALSE(handoff.pushPacket(makePacket(key, player::StreamKind::Subtitle, 10, 4)));
}

TEST_CASE("m3 io handoff retains refused packets") {
    player::QueueLimits limits;
    limits.maxPackets = 1;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(1, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 1, 4)));

    std::atomic<bool> started{false};
    std::atomic<bool> pushed{false};
    std::atomic<bool> result{false};
    std::string delivered;
    std::thread producer([&] {
        player::IoPacket blocked = makePacket(key, player::StreamKind::Video, 2, 6);
        started.store(true);
        result.store(handoff.pushPacket(std::move(blocked)));
        pushed.store(true);
    });
    REQUIRE(waitFlag(started));
    std::this_thread::sleep_for(20ms);
    // Saturated: the producer still holds its packet, nothing was dropped.
    CHECK_FALSE(pushed.load());
    CHECK(handoff.buffered(player::StreamKind::Video) == 1);

    auto first = handoff.pollPacket(player::StreamKind::Video);
    REQUIRE(first.has_value());
    CHECK(first->packet.seq == 1);
    // The wake keeps the identical payload and timestamp the producer held.
    bool woke = false;
    for (int i = 0; i < 2000 && !woke; ++i) {
        woke = pushed.load();
        if (!woke) std::this_thread::sleep_for(1ms);
    }
    REQUIRE(woke);
    producer.join();
    CHECK(result.load());
    auto second = handoff.pollPacket(player::StreamKind::Video);
    REQUIRE(second.has_value());
    CHECK(second->packet.seq == 2);
    CHECK(second->packet.size() == 6);
    CHECK(*second->packet.data == std::string(6, 'a' + 2));
    CHECK(second->packet.ptsNs == 2000000);
}

TEST_CASE("m3 io handoff preserves fifo under pressure") {
    player::QueueLimits limits;
    limits.maxPackets = 4;
    limits.maxBytes = 64;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(1, 2);
    handoff.beginAttempt(key);

    constexpr uint64_t kPackets = 200;
    std::atomic<bool> producerDone{false};
    std::thread producer([&] {
        for (uint64_t seq = 1; seq <= kPackets; ++seq) {
            // Video fills and blocks the lane, audio is pushed around it.
            if (!handoff.pushPacket(makePacket(key, player::StreamKind::Video, seq * 2, 4))) {
                producerDone.store(true);
                return;
            }
            if (!handoff.pushPacket(makePacket(key, player::StreamKind::Audio, seq * 2 + 1, 4)))
                return;
        }
        producerDone.store(true);
    });

    std::vector<uint64_t> videoSeqs;
    std::vector<uint64_t> audioSeqs;
    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    while ((videoSeqs.size() < kPackets || audioSeqs.size() < kPackets) &&
           std::chrono::steady_clock::now() < deadline) {
        if (auto pkt = handoff.pollPacket(player::StreamKind::Video))
            videoSeqs.push_back(pkt->packet.seq);
        if (auto pkt = handoff.pollPacket(player::StreamKind::Audio))
            audioSeqs.push_back(pkt->packet.seq);
    }
    producer.join();
    REQUIRE(videoSeqs.size() == kPackets);
    REQUIRE(audioSeqs.size() == kPackets);
    CHECK(producerDone.load());
    CHECK(handoff.bytes() == 0);
    for (uint64_t i = 0; i < kPackets; ++i) {
        // Per-lane FIFO: sequence order is preserved across the whole transfer.
        CHECK(videoSeqs[i] == (i + 1) * 2);
        CHECK(audioSeqs[i] == (i + 1) * 2 + 1);
    }
}

TEST_CASE("m3 io cancellation wakes full queues") {
    player::QueueLimits limits;
    limits.maxPackets = 1;
    limits.maxBytes = 64;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(2, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Audio, 2, 4)));

    std::atomic<bool> started{false};
    std::atomic<bool> pushed{false};
    std::atomic<bool> result{true};
    std::thread producer([&] {
        started.store(true);
        result.store(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 3, 4)));
        pushed.store(true);
    });
    REQUIRE(waitFlag(started));
    std::this_thread::sleep_for(20ms);
    REQUIRE_FALSE(pushed.load());
    CHECK(handoff.attemptAlive(key));

    handoff.cancel(key);
    REQUIRE(waitFlag(pushed));
    producer.join();
    CHECK_FALSE(result.load());
    CHECK_FALSE(handoff.attemptAlive(key));
    // Cancellation invalidates the buffered media instead of delivering it late.
    CHECK(handoff.buffered(player::StreamKind::Video) == 0);
    CHECK(handoff.buffered(player::StreamKind::Audio) == 0);
    CHECK(handoff.bytes() == 0);
    CHECK(handoff.stats().dropped == 2);
    CHECK_FALSE(handoff.pollPacket(player::StreamKind::Video).has_value());
}

TEST_CASE("m3 io stale attempts cannot deliver") {
    player::QueueLimits limits;
    limits.maxPackets = 2;
    limits.maxBytes = 64;
    player::IoHandoff handoff(limits);
    const player::AttemptKey oldKey = makeKey(3, 1);
    const player::AttemptKey newKey = makeKey(4, 1);
    handoff.beginAttempt(oldKey);
    REQUIRE(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Video, 2, 4)));
    REQUIRE(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Audio, 3, 4)));
    REQUIRE(handoff.pushControl(makeEvent(oldKey, player::IoEvent::Kind::Prepared)));

    // A producer blocked on the superseded attempt wakes with a refusal.
    std::atomic<bool> started{false};
    std::atomic<bool> pushed{false};
    std::atomic<bool> result{true};
    std::thread producer([&] {
        started.store(true);
        result.store(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Video, 4, 4)));
        pushed.store(true);
    });
    REQUIRE(waitFlag(started));
    std::this_thread::sleep_for(20ms);
    REQUIRE_FALSE(pushed.load());

    handoff.beginAttempt(newKey);
    REQUIRE(waitFlag(pushed));
    producer.join();
    CHECK_FALSE(result.load());

    // Nothing from the old attempt survives, and late arrivals are refused.
    CHECK(handoff.buffered(player::StreamKind::Video) == 0);
    CHECK(handoff.buffered(player::StreamKind::Audio) == 0);
    CHECK(handoff.bytes() == 0);
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK_FALSE(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Video, 5, 4)));
    CHECK_FALSE(handoff.pushControl(makeEvent(oldKey, player::IoEvent::Kind::EndOfInput, 3)));
    CHECK_FALSE(handoff.attemptAlive(oldKey));
    CHECK(handoff.attemptAlive(newKey));

    // The new attempt delivers only its own work.
    REQUIRE(handoff.pushPacket(makePacket(newKey, player::StreamKind::Video, 6, 4)));
    auto pkt = handoff.pollPacket(player::StreamKind::Video);
    REQUIRE(pkt.has_value());
    CHECK(pkt->key == newKey);
    CHECK(pkt->packet.seq == 6);
}

TEST_CASE("m3 io eof cannot overtake selected packets") {
    player::QueueLimits limits;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(4, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 2, 4)));
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Audio, 3, 4)));

    // Control is independent of packet capacity: evidence arrives while media
    // is still queued, and EndOfInput is the only event that waits.
    auto inventory = std::make_shared<const player::OpenedMedia>();
    player::IoEvent opened = makeEvent(key, player::IoEvent::Kind::Opened);
    opened.inventory = inventory;
    REQUIRE(handoff.pushControl(std::move(opened)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 3)));
    auto first = handoff.pollControl();
    REQUIRE(first.has_value());
    CHECK(first->kind == player::IoEvent::Kind::Opened);
    CHECK(first->inventory.get() == inventory.get());
    CHECK_FALSE(handoff.pollControl().has_value());

    CHECK(popSeq(handoff, player::StreamKind::Video) == 1);
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK(popSeq(handoff, player::StreamKind::Video) == 2);
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK(popSeq(handoff, player::StreamKind::Audio) == 3);

    auto eof = handoff.pollControl();
    REQUIRE(eof.has_value());
    CHECK(eof->kind == player::IoEvent::Kind::EndOfInput);
    CHECK(eof->lastSequence == 3);

    // An under-reported watermark cannot let EOF overtake queued media either.
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 9, 4)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 0)));
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK(popSeq(handoff, player::StreamKind::Video) == 9);
    auto clamped = handoff.pollControl();
    REQUIRE(clamped.has_value());
    CHECK(clamped->kind == player::IoEvent::Kind::EndOfInput);
}

TEST_CASE("m3 io close acknowledgement survives cancellation") {
    player::IoHandoff handoff;
    const player::AttemptKey key = makeKey(5, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 1, 4)));

    handoff.cancel(key);
    handoff.requestClose(key);
    CHECK_FALSE(handoff.closed(key));
    CHECK_FALSE(handoff.waitClosed(key, 20ms));
    // Cancelled work still reports: the terminal evidence is accepted.
    CHECK(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Cancelled)));
    CHECK_FALSE(handoff.attemptAlive(key));

    handoff.acknowledgeClosed(key);
    CHECK(handoff.closed(key));
    CHECK(handoff.waitClosed(key, 20ms));

    // The ack is keyed by session, so it still settles after the next attempt
    // takes over the handoff.
    const player::AttemptKey nextKey = makeKey(6, 1);
    handoff.requestClose(key);
    handoff.beginAttempt(nextKey);
    handoff.acknowledgeClosed(key);
    CHECK(handoff.waitClosed(key, 20ms));
    CHECK(handoff.attemptAlive(nextKey));
}

TEST_CASE("m3 io post-cancel success evidence is refused") {
    player::IoHandoff handoff;
    const player::AttemptKey key = makeKey(7, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Opened)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Prepared)));
    auto opened = handoff.pollControl();
    REQUIRE(opened.has_value());
    CHECK(opened->kind == player::IoEvent::Kind::Opened);

    handoff.cancel(key);
    // A cancelled attempt has no success to publish, even for its own key.
    CHECK_FALSE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Opened)));
    CHECK_FALSE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Prepared)));
    CHECK_FALSE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::SeekCompleted)));
    CHECK_FALSE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 0)));

    // Terminal evidence is still accepted and is what the consumer sees.
    CHECK(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Cancelled)));
    auto cancelled = handoff.pollControl();
    REQUIRE(cancelled.has_value());
    CHECK(cancelled->kind == player::IoEvent::Kind::Cancelled);
    CHECK_FALSE(handoff.pollControl().has_value());
}

TEST_CASE("m3 io close acknowledgements belong to their session") {
    player::IoHandoff handoff;
    const player::AttemptKey first = makeKey(8, 1);
    const player::AttemptKey second = makeKey(9, 1);
    handoff.beginAttempt(first);
    handoff.requestClose(first);
    handoff.acknowledgeClosed(first);

    handoff.beginAttempt(second);
    handoff.requestClose(second);
    // The newer attempt's acknowledgement must not overwrite the earlier one.
    handoff.acknowledgeClosed(second);
    CHECK(handoff.closed(first));
    CHECK(handoff.waitClosed(first, 20ms));
    CHECK(handoff.closed(second));
    CHECK(handoff.waitClosed(second, 20ms));
    CHECK_FALSE(handoff.closed(makeKey(10, 1)));
}

TEST_CASE("m3 io close discards queued delivery") {
    player::QueueLimits limits;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(11, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Audio, 2, 4)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Prepared)));

    handoff.requestClose(key);
    // Nothing of the delivery that is ending may be retrieved after the close is
    // acknowledged.
    CHECK_FALSE(handoff.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(handoff.pollPacket(player::StreamKind::Audio).has_value());
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK(handoff.bytes() == 0);
    CHECK_FALSE(handoff.attemptAlive(key));
    // The reclamation proof itself is still delivered.
    handoff.acknowledgeClosed(key);
    CHECK(handoff.waitClosed(key, 20ms));
}

TEST_CASE("m3 io terminal evidence is not delayed by a blocked eof") {
    player::QueueLimits limits;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(12, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 3, 4)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 3)));
    player::IoEvent failed = makeEvent(key, player::IoEvent::Kind::Failed);
    failed.error = "decoder rejected the packet";
    REQUIRE(handoff.pushControl(std::move(failed)));
    // Media is still queued, so EOF waits: the failure does not.
    auto event = handoff.pollControl();
    REQUIRE(event.has_value());
    CHECK(event->kind == player::IoEvent::Kind::Failed);
    CHECK(event->error == "decoder rejected the packet");
    // The blocked EOF is stale after the failure: it is never published later.
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK(popSeq(handoff, player::StreamKind::Video) == 3);
}

TEST_CASE("m3 io control evidence waits for capacity instead of expiring") {
    player::IoHandoff handoff({}, 1);
    const player::AttemptKey key = makeKey(13, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Opened)));

    // The queue is full: EOF is not optional evidence, so the producer waits
    // here instead of dropping it after a timeout.
    std::atomic<bool> started{false};
    std::atomic<bool> pushed{false};
    std::atomic<bool> result{false};
    std::thread producer([&] {
        started.store(true);
        result.store(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 0)));
        pushed.store(true);
    });
    REQUIRE(waitFlag(started));
    std::this_thread::sleep_for(20ms);
    CHECK_FALSE(pushed.load());

    auto opened = handoff.pollControl();
    REQUIRE(opened.has_value());
    CHECK(opened->kind == player::IoEvent::Kind::Opened);
    REQUIRE(waitFlag(pushed));
    producer.join();
    CHECK(result.load());
    auto eof = handoff.pollControl();
    REQUIRE(eof.has_value());
    CHECK(eof->kind == player::IoEvent::Kind::EndOfInput);
    CHECK(handoff.stats().controlsRejected == 0);

    // Terminal evidence never waits, even with the queue still full.
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Opened)));
    CHECK(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Failed)));
    auto queued = handoff.pollControl();
    REQUIRE(queued.has_value());
    CHECK(queued->kind == player::IoEvent::Kind::Opened);
    auto failed = handoff.pollControl();
    REQUIRE(failed.has_value());
    CHECK(failed->kind == player::IoEvent::Kind::Failed);
}

TEST_CASE("m3 io advances to the seek segment and drops the previous one") {
    player::QueueLimits limits;
    limits.maxPackets = 2;
    player::IoHandoff handoff(limits);
    const player::AttemptKey first = makeKey(14, 1);
    const player::AttemptKey seek = makeKey(14, 2);
    const player::AttemptKey select = makeKey(14, 2, 1);
    handoff.beginAttempt(first);
    REQUIRE(handoff.pushPacket(makePacket(first, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(first, player::StreamKind::Audio, 2, 4)));
    REQUIRE(handoff.pushControl(makeEvent(first, player::IoEvent::Kind::EndOfInput, 2)));

    // The whole key must move forward: repeating it or naming an older segment
    // describes no new work and cannot retarget the attempt.
    CHECK_FALSE(handoff.advanceAttempt(first));
    CHECK_FALSE(handoff.advanceAttempt(makeKey(15, 2)));
    // A new segment discards the previous one's media and its queued EOF, which
    // would otherwise look like a valid end of the new segment.
    REQUIRE(handoff.advanceAttempt(seek));
    CHECK(handoff.bytes() == 0);
    CHECK_FALSE(handoff.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK_FALSE(handoff.pushPacket(makePacket(first, player::StreamKind::Video, 3, 4)));
    CHECK_FALSE(handoff.pushControl(makeEvent(first, player::IoEvent::Kind::EndOfInput, 2)));
    CHECK(handoff.attemptAlive(seek));

    // A selection keeps the session and segment and moves the track revision.
    CHECK_FALSE(handoff.advanceAttempt(seek));
    CHECK_FALSE(handoff.advanceAttempt(makeKey(14, 1, 2)));
    REQUIRE(handoff.advanceAttempt(select));
    REQUIRE(handoff.pushPacket(makePacket(select, player::StreamKind::Video, 4, 4)));
    auto packet = handoff.pollPacket(player::StreamKind::Video);
    REQUIRE(packet.has_value());
    CHECK(packet->key == select);
}

TEST_CASE("m3 io advancing the identity wakes a producer parked in push packet") {
    player::QueueLimits limits;
    limits.maxPackets = 1;
    player::IoHandoff handoff(limits);
    const player::AttemptKey first = makeKey(16, 1);
    const player::AttemptKey seek = makeKey(16, 2);
    handoff.beginAttempt(first);
    REQUIRE(handoff.pushPacket(makePacket(first, player::StreamKind::Video, 1, 4)));

    std::atomic<bool> started{false};
    std::atomic<bool> pushed{false};
    std::atomic<bool> result{true};
    std::thread producer([&] {
        started.store(true);
        result.store(handoff.pushPacket(makePacket(first, player::StreamKind::Video, 2, 4)));
        pushed.store(true);
    });
    REQUIRE(waitFlag(started));
    std::this_thread::sleep_for(20ms);
    REQUIRE_FALSE(pushed.load());

    // The lane is still full, so only the identity advance can free the
    // producer: the seek command wakes it and its stale packet is refused.
    REQUIRE(handoff.advanceAttempt(seek));
    REQUIRE(waitFlag(pushed));
    producer.join();
    CHECK_FALSE(result.load());
    CHECK(handoff.buffered(player::StreamKind::Video) == 0);
}

TEST_CASE("m3 io cancel and close still name the attempt after a seek") {
    player::IoHandoff handoff;
    const player::AttemptKey first = makeKey(17, 1);
    const player::AttemptKey seek = makeKey(17, 2);
    handoff.beginAttempt(first);
    REQUIRE(handoff.advanceAttempt(seek));

    // Another session names no attempt here, so it cannot cancel this one.
    handoff.cancel(makeKey(18, 1));
    CHECK(handoff.attemptAlive(seek));

    handoff.cancel(seek);
    CHECK_FALSE(handoff.attemptAlive(seek));
    // The close that follows is still this session's, mapped to the key it was
    // requested with. Terminal evidence names the session, so the closed
    // attempt is reported even for the segment key close() carried.
    handoff.requestClose(seek);
    CHECK(handoff.pushControl(makeEvent(first, player::IoEvent::Kind::Closed)));
    handoff.acknowledgeClosed(seek);
    CHECK(handoff.waitClosed(seek, 20ms));
    CHECK(handoff.closed(first));
    auto closed = handoff.pollControl();
    REQUIRE(closed.has_value());
    CHECK(closed->kind == player::IoEvent::Kind::Closed);
}
