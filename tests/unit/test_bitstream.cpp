#include <doctest.h>
#include "player/bitstream.hpp"

// Synthetic Annex-B: VPS-like NAL (type 32) + SEI prefix NAL (type 39)
// carrying one HDR10+ message (type 4, B5 00 3C 00 01...) + one other
// message (type 1, "AB"), and a slice NAL (type 1). strip must drop only
// the HDR10+ message.
static std::string nal(const std::vector<unsigned char>& b) {
    std::string s("\x00\x00\x00\x01", 4); for (auto c : b) s += (char)c; return s;
}
TEST_CASE("stripHevcHdr10PlusSei: drops HDR10+, keeps rest") {
    std::string in = nal({0x40, 0x01, 0xAA}); // VPS type32
    in += nal({0x4E, 0x01,             // SEI prefix type39
               4, 7, 0xB5, 0x00, 0x3C, 0x00, 0x01, 0xAA, 0xBB, // HDR10+
               1, 2, 'A', 'B', 0x80});
    in += nal({0x02, 0x01, 0xCC}); // slice type1
    const std::string out = player::stripHevcHdr10PlusSei(in);
    CHECK(out.find(std::string("\xB5\x00\x3C\x00\x01", 5)) == std::string::npos);
    CHECK(out.find("AB") != std::string::npos);
    CHECK(out.find("\xAA") != std::string::npos);
    CHECK(out.find("\xCC") != std::string::npos);
    // Idempotent / no-op without HDR10+:
    CHECK(player::stripHevcHdr10PlusSei(out) == out);
    const std::string plain = nal({0x40, 0x01, 0xAA});
    CHECK(player::stripHevcHdr10PlusSei(plain) == plain);
}
