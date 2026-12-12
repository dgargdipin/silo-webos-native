#include <doctest.h>

#include <string>

#include "player/packet_queue.hpp"

namespace {

player::Packet makePacket(player::StreamKind kind, int64_t ptsNs, const std::string& bytes, uint64_t seq) {
    player::Packet p;
    p.kind = kind;
    p.streamIndex = kind == player::StreamKind::Video ? 0 : 1;
    p.hasPts = true;
    p.ptsNs = ptsNs;
    p.dtsNs = ptsNs;
    p.data = std::make_shared<const std::string>(bytes);
    p.seq = seq;
    return p;
}

} // namespace

TEST_CASE("packet queue: FIFO accept + pop accounting") {
    player::PacketQueue q;
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 0, "aaaa", 1)) == player::PushResult::Ok);
    REQUIRE(q.push(makePacket(player::StreamKind::Audio, 100, "bb", 2)) == player::PushResult::Ok);
    CHECK(q.size() == 2);
    CHECK(q.bytes() == 6);
    REQUIRE(q.head() != nullptr);
    CHECK(q.head()->seq == 1);
    REQUIRE(q.popAccepted());
    CHECK(q.head()->seq == 2);
    CHECK(q.bytes() == 2);
    CHECK(q.pushed() == 2);
    CHECK(q.accepted() == 1);
}

TEST_CASE("packet queue: full queue retains head packet byte-for-byte") {
    player::PacketQueue q(player::QueueLimits{2, 1024, 1600000000LL});
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 0, "first", 10)) == player::PushResult::Ok);
    const std::string* headData = q.head()->data.get();
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 100, "second", 11)) == player::PushResult::Ok);
    // BufferFull path: producer retries later with identical packet.
    CHECK(q.push(makePacket(player::StreamKind::Video, 200, "third", 12)) == player::PushResult::FullPackets);
    REQUIRE(q.head() != nullptr);
    CHECK(q.head()->seq == 10);
    CHECK(q.head()->data.get() == headData); // same immutable buffer
    CHECK(*q.head()->data == "first");
    CHECK(q.rejected() == 1);
}

TEST_CASE("packet queue: byte bound enforced") {
    player::PacketQueue q(player::QueueLimits{100, 5, 1600000000LL});
    REQUIRE(q.push(makePacket(player::StreamKind::Audio, 0, "12345", 1)) == player::PushResult::Ok);
    CHECK(q.push(makePacket(player::StreamKind::Audio, 1, "x", 2)) == player::PushResult::FullBytes);
    CHECK(q.size() == 1);
}

TEST_CASE("packet queue: feed-ahead gate vs presentation PTS") {
    player::PacketQueue q(player::QueueLimits{100, 1 << 20, 1600000000LL});
    // Presentation unknown: anything accepted.
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 5000000000LL, "v", 1)) == player::PushResult::Ok);
    q.clear();
    q.setPresentationPtsNs(0, true);
    CHECK(q.push(makePacket(player::StreamKind::Video, 1700000000LL, "v", 2)) == player::PushResult::TooFarAhead);
    CHECK(q.push(makePacket(player::StreamKind::Video, 1600000000LL, "v", 3)) == player::PushResult::Ok);
}

TEST_CASE("packet queue: producer mutating source bytes cannot affect queued packet") {
    std::string source = "original";
    player::Packet p;
    p.kind = player::StreamKind::Audio;
    p.data = std::make_shared<const std::string>(source);
    player::PacketQueue q;
    REQUIRE(q.push(std::move(p)) == player::PushResult::Ok);
    source.assign("MUTATED!");
    REQUIRE(q.head() != nullptr);
    CHECK(*q.head()->data == "original");
}

TEST_CASE("packet queue: rejected push leaves the packet intact for retry") {
    // Producer keeps ownership on rejection (FullPackets/FullBytes/
    // TooFarAhead) so the identical packet can be retried later.
    player::PacketQueue q(player::QueueLimits{1, 1024, 1600000000LL});
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 0, "first", 1)) == player::PushResult::Ok);
    player::Packet second = makePacket(player::StreamKind::Video, 100, "second", 2);
    CHECK(q.push(std::move(second)) == player::PushResult::FullPackets);
    REQUIRE(second.data != nullptr);
    CHECK(*second.data == "second");
    CHECK(second.seq == 2);
}
