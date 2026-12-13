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

TEST_CASE("m3 io a new segment is admitted against the same session") {
    player::QueueLimits limits;
    limits.maxPackets = 1;
    player::IoHandoff handoff(limits);
    const player::AttemptKey first = makeKey(5, 1);
    const player::AttemptKey seek = makeKey(5, 2);
    handoff.beginAttempt(first);
    REQUIRE(handoff.pushPacket(makePacket(first, player::StreamKind::Video, 1, 4)));

    // The identity a command carries is what advances the attempt: a repeated
    // or older segment describes nothing new and is refused.
    CHECK_FALSE(handoff.advanceAttempt(first));
    CHECK_FALSE(handoff.advanceAttempt(makeKey(5, 0)));
    CHECK_FALSE(handoff.advanceAttempt(makeKey(6, 3))); // another session

    // A producer blocked on the full lane wakes when the segment advances.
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

    REQUIRE(handoff.advanceAttempt(seek));
    REQUIRE(waitFlag(pushed));
    producer.join();
    CHECK_FALSE(result.load());
    // The previous segment's media left with it.
    CHECK(handoff.buffered(player::StreamKind::Video) == 0);
    // The attempt itself survives the segment change: same session, new media.
    CHECK_FALSE(handoff.attemptAlive(first));
    CHECK(handoff.attemptAlive(seek));
    CHECK_FALSE(handoff.pushPacket(makePacket(first, player::StreamKind::Video, 3, 4)));
    REQUIRE(handoff.pushPacket(makePacket(seek, player::StreamKind::Video, 4, 4)));
    auto pkt = handoff.pollPacket(player::StreamKind::Video);
    REQUIRE(pkt.has_value());
    CHECK(pkt->key == seek);
    CHECK(pkt->packet.seq == 4);

    // A selection moves the revision of the same segment.
    const player::AttemptKey select = makeKey(5, 2, 1);
    CHECK_FALSE(handoff.advanceAttempt(seek));
    REQUIRE(handoff.advanceAttempt(select));
    CHECK(handoff.attemptAlive(select));
}

TEST_CASE("m3 io eof cannot overtake selected packets") {
    player::QueueLimits limits;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(7, 1);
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

TEST_CASE("m3 io an old segment's eof cannot complete the new segment") {
    player::QueueLimits limits;
    limits.maxPackets = 2;
    player::IoHandoff handoff(limits);
    const player::AttemptKey oldKey = makeKey(8, 1);
    const player::AttemptKey newKey = makeKey(8, 2);
    handoff.beginAttempt(oldKey);
    REQUIRE(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(oldKey, player::StreamKind::Audio, 2, 4)));
    REQUIRE(handoff.pushControl(makeEvent(oldKey, player::IoEvent::Kind::EndOfInput, 2)));
    // EOF waits for the media still in flight, so it is queued and looks valid.
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK(popSeq(handoff, player::StreamKind::Video) == 1);
    CHECK(popSeq(handoff, player::StreamKind::Audio) == 2);

    // The seek arrives before the consumer polls the now-deliverable EOF: it
    // belongs to the previous segment and must never complete the new one.
    REQUIRE(handoff.advanceAttempt(newKey));
    CHECK_FALSE(handoff.pollControl().has_value());
    CHECK_FALSE(handoff.pushControl(makeEvent(oldKey, player::IoEvent::Kind::EndOfInput, 2)));

    // The new segment's own evidence is what the consumer sees.
    REQUIRE(handoff.pushPacket(makePacket(newKey, player::StreamKind::Video, 3, 4)));
    auto pkt = handoff.pollPacket(player::StreamKind::Video);
    REQUIRE(pkt.has_value());
    CHECK(pkt->key == newKey);
    REQUIRE(handoff.pushControl(makeEvent(newKey, player::IoEvent::Kind::EndOfInput, 3)));
    auto eof = handoff.pollControl();
    REQUIRE(eof.has_value());
    CHECK(eof->key == newKey);
    CHECK(eof->kind == player::IoEvent::Kind::EndOfInput);
    CHECK(eof->lastSequence == 3);
}

TEST_CASE("m3 io close purges packets and ordinary evidence") {
    player::QueueLimits limits;
    limits.maxPackets = 4;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(9, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 1, 4)));
    REQUIRE(handoff.pushPacket(makePacket(key, player::StreamKind::Audio, 2, 4)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Prepared)));

    handoff.requestClose(key);
    // The delivery this attempt was making is over: nothing is retrievable.
    CHECK(handoff.buffered(player::StreamKind::Video) == 0);
    CHECK(handoff.bytes() == 0);
    CHECK_FALSE(handoff.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(handoff.pollControl().has_value());

    // Terminal evidence for the closing attempt is still accepted, and the
    // acknowledgement is what proves reclamation.
    CHECK(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Closed)));
    auto closed = handoff.pollControl();
    REQUIRE(closed.has_value());
    CHECK(closed->kind == player::IoEvent::Kind::Closed);
    CHECK_FALSE(handoff.closed(key));
    CHECK_FALSE(handoff.waitClosed(key, 20ms));
    handoff.acknowledgeClosed(key);
    CHECK(handoff.waitClosed(key, 20ms));
    // Nothing arrives after the acknowledgement either.
    CHECK_FALSE(handoff.pushPacket(makePacket(key, player::StreamKind::Video, 3, 4)));
    CHECK_FALSE(handoff.pollPacket(player::StreamKind::Video).has_value());
}

TEST_CASE("m3 io close acknowledgement survives cancellation") {
    player::IoHandoff handoff;
    const player::AttemptKey key = makeKey(10, 1);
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

    // The ack belongs to the session, so it still settles after the next
    // attempt takes over the handoff.
    const player::AttemptKey nextKey = makeKey(11, 1);
    handoff.requestClose(key);
    handoff.beginAttempt(nextKey);
    handoff.acknowledgeClosed(key);
    CHECK(handoff.waitClosed(key, 20ms));
    CHECK(handoff.attemptAlive(nextKey));
}

TEST_CASE("m3 io post-cancel success evidence is refused") {
    player::IoHandoff handoff;
    const player::AttemptKey key = makeKey(12, 1);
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

TEST_CASE("m3 io close acknowledgements belong to their attempt") {
    player::IoHandoff handoff;
    const player::AttemptKey first = makeKey(13, 1);
    const player::AttemptKey second = makeKey(14, 1);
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
    CHECK_FALSE(handoff.closed(makeKey(15, 1)));
}

TEST_CASE("m3 io terminal evidence is not delayed by a blocked eof") {
    player::QueueLimits limits;
    player::IoHandoff handoff(limits);
    const player::AttemptKey key = makeKey(16, 1);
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

TEST_CASE("m3 io a saturated control queue cannot lose required completion") {
    player::IoHandoff handoff({}, 2);
    const player::AttemptKey key = makeKey(17, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Opened)));
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Prepared)));

    // A full control queue parks the producer instead of expiring the event:
    // position and EOF evidence are required, not optional.
    std::atomic<bool> seekPushed{false};
    std::atomic<bool> eofPushed{false};
    std::thread producer([&] {
        seekPushed.store(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::SeekCompleted)));
        eofPushed.store(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 0)));
    });
    std::this_thread::yield();
    std::this_thread::sleep_for(20ms);
    CHECK_FALSE(seekPushed.load());
    CHECK_FALSE(eofPushed.load());

    REQUIRE(handoff.pollControl()->kind == player::IoEvent::Kind::Opened);
    REQUIRE(waitFlag(seekPushed)); // parked until the consumer made room
    CHECK(handoff.pollControl()->kind == player::IoEvent::Kind::Prepared);
    CHECK(handoff.pollControl()->kind == player::IoEvent::Kind::SeekCompleted);
    REQUIRE(waitFlag(eofPushed)); // and parked again for the EOF, which arrives
    producer.join();
    auto eof = handoff.pollControl();
    REQUIRE(eof.has_value());
    CHECK(eof->kind == player::IoEvent::Kind::EndOfInput);
    CHECK(handoff.stats().controlsRejected == 0);
}

TEST_CASE("m3 io a parked control producer wakes when the attempt ends") {
    player::IoHandoff handoff({}, 1);
    const player::AttemptKey key = makeKey(18, 1);
    handoff.beginAttempt(key);
    REQUIRE(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::Opened)));

    std::atomic<bool> pushed{true};
    std::atomic<bool> finished{false};
    std::thread producer([&] {
        pushed.store(handoff.pushControl(makeEvent(key, player::IoEvent::Kind::EndOfInput, 0)));
        finished.store(true);
    });
    std::this_thread::sleep_for(20ms);
    REQUIRE_FALSE(finished.load());

    // Cancellation is what a parked producer must observe, not a timeout.
    handoff.cancel(key);
    REQUIRE(waitFlag(finished));
    producer.join();
    CHECK_FALSE(pushed.load());
}
