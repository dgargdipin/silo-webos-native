#include <doctest.h>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "player/dv_fel_session.hpp"

namespace {

player::Packet makeVideoPacket(std::string bytes, int64_t ptsNs, bool key = false) {
    player::Packet p;
    p.kind = player::StreamKind::Video;
    p.streamIndex = 0;
    p.ptsNs = ptsNs;
    p.dtsNs = ptsNs;
    p.hasPts = true;
    p.hasDts = true;
    p.keyFrame = key;
    p.data = std::make_shared<const std::string>(std::move(bytes));
    return p;
}

} // namespace

TEST_CASE("extractHevcAnnexBParamSets keeps only VPS/SPS/PPS with 4-byte start codes") {
    // 3-byte SC + VPS(32 -> 0x40), 4-byte SC + IDR(19 -> 0x26), 3-byte SC + SPS(33 -> 0x42),
    // 4-byte SC + PPS(34 -> 0x44), 4-byte SC + RPU(62 -> 0x7C).
    const std::vector<uint8_t> stream = {
        0x00, 0x00, 0x01, 0x40, 0x01, 0xAA,
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xBB,
        0x00, 0x00, 0x01, 0x42, 0x01, 0xCC, 0xDD,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xEE,
        0x00, 0x00, 0x00, 0x01, 0x7C, 0x01, 0xFF,
    };
    const std::vector<uint8_t> got =
        player::extractHevcAnnexBParamSets(stream.data(), stream.size());
    const std::vector<uint8_t> want = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0xAA,
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0xCC, 0xDD,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xEE,
    };
    CHECK(got == want);
}

TEST_CASE("DvFelSession falls back preserving raw startup packets on non-FEL/invalid data") {
    player::DvFelSession::Config cfg;
    cfg.fpsRate = 24000;
    cfg.fpsScale = 1001;
    cfg.webos26 = false;
    player::DvFelSession session(cfg);
    CHECK(session.state() == player::DvFelSession::State::Probing);

    bool armCalled = false;
    auto armFn = [&]() {
        armCalled = true;
        return true;
    };

    // Push malformed Annex-B packets; felshvc will reject or exhaust probe
    // budget, and every raw startup packet must be replayed intact in order.
    const std::string raw1(std::string("\x00\x00\x00\x01\x40\x01\x00\x00\x00", 9));
    const std::string raw2(std::string("\x00\x00\x00\x01\x26\x01\x11\x22\x33", 9));
    session.pushVideo(makeVideoPacket(raw1, 1000, true), armFn);
    if (session.state() == player::DvFelSession::State::Probing) {
        session.pushVideo(makeVideoPacket(raw2, 2000, false), armFn);
        session.onDrain();
    }
    CHECK(!armCalled);
    CHECK(session.state() == player::DvFelSession::State::Fallback);
    REQUIRE(session.hasPending());
    CHECK(*session.frontPending().data == raw1);
    CHECK(session.frontPending().ptsNs == 1000);
    CHECK(session.frontPending().feedPtsNs() == 1000);
    session.popPending();

    // Subsequent packets in Fallback pass straight through without loss.
    const std::string raw3(std::string("\x00\x00\x00\x01\x02\x01\x44", 7));
    while (session.hasPending()) session.popPending();
    session.pushVideo(makeVideoPacket(raw3, 3000, false), armFn);
    REQUIRE(session.hasPending());
    CHECK(*session.frontPending().data == raw3);
    CHECK(session.frontPending().ptsNs == 3000);
    CHECK(session.frontPending().feedPtsNs() == 3000);
}
