#include <doctest.h>
#include "player/bitstream.hpp"

#ifdef SILO_HAVE_FFMPEG
#include <filesystem>

#include "player/demuxer.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif
#endif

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

TEST_CASE("stripHevcHdr10PlusSei: RBSP unescape/escape (mixed SEI survives)") {
    // Build the SEI RBSP, escape it as a real encoder would (00 00 0x ->
    // 00 00 03 0x), then check the stripper parses unescaped payloads and
    // re-escapes the kept one byte-exactly.
    auto escape = [](const std::string& rbsp) {
        std::string out;
        int zeros = 0;
        for (unsigned char c : rbsp) {
            if (zeros >= 2 && c <= 3) { out.push_back(3); zeros = 0; }
            out.push_back((char)c);
            zeros = (c == 0) ? zeros + 1 : 0;
        }
        return out;
    };
    const std::string hdr = std::string("\x04\x07\xB5\x00\x3C\x00\x01\xAA\xBB", 9);
    const std::string keep = std::string("\x05\x04\x00\x00\x01\x02", 6); // user data, needs escaping
    const std::string rbsp = hdr + keep + '\x80';
    std::vector<unsigned char> sei = {0x4E, 0x01};
    for (unsigned char c : escape(rbsp)) sei.push_back(c);
    const std::string in = nal(sei);
    const std::string out = player::stripHevcHdr10PlusSei(in);
    CHECK(out.find(std::string("\xB5\x00\x3C\x00\x01", 5)) == std::string::npos);
    std::vector<unsigned char> expect = {0x4E, 0x01};
    for (unsigned char c : escape(keep + '\x80')) expect.push_back(c);
    CHECK(out == nal(expect)); // kept payload re-escaped exactly, no damage
}

TEST_CASE("stripHevcHdr10PlusSei: truncated SEI after HDR10+ is kept intact") {
    // HDR10+ payload followed by a payload whose declared size runs past
    // the NAL: a partial rewrite would corrupt the stream, so keep it.
    std::vector<unsigned char> sei = {0x4E, 0x01,
                                     4, 7, 0xB5, 0x00, 0x3C, 0x00, 0x01, 0xAA, 0xBB,
                                     5, 9, 'x', 'y'}; // size 9, only 2 bytes present
    const std::string in = nal(sei);
    CHECK(player::stripHevcHdr10PlusSei(in) == in);
}

TEST_CASE("stripHevcDolbyVisionNals: drops RPU(62)/EL(63), keeps base") {
    std::string in = nal({0x40, 0x01, 0xAA});       // VPS 32
    in += nal({0x7C, 0x01, 0x11, 0x22});             // RPU 62
    in += nal({0x7E, 0x01, 0x33});                   // EL 63
    in += nal({0x02, 0x01, 0xCC});                   // slice 1
    const std::string out = player::stripHevcDolbyVisionNals(in);
    CHECK(out.find(std::string("\x11\x22", 2)) == std::string::npos);
    CHECK(out.find(std::string("\x33", 1)) == std::string::npos);
    CHECK(out.find("\xAA") != std::string::npos);
    CHECK(out.find("\xCC") != std::string::npos);
    const std::string plain = nal({0x40, 0x01, 0xAA});
    CHECK(player::stripHevcDolbyVisionNals(plain) == plain);
}

#ifdef SILO_HAVE_FFMPEG
TEST_CASE("annexb converter: HDR10+ SEI is preserved unless stripping is asked for") {
    // The fixture carries a real HDR10+ SEI in its first access units; a
    // plain conversion must not demote it to HDR10.
    std::string path;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/spike-hdr10plus.mp4";
        if (std::filesystem::exists(candidate)) {
            path = candidate;
            break;
        }
    }
    REQUIRE_FALSE(path.empty());
    player::Demuxer demux;
    std::string error;
    REQUIRE(demux.open(path, error));
    const player::StreamInfo* video = demux.findStream(player::StreamKind::Video);
    REQUIRE(video != nullptr);
    player::AnnexBConverter converter;
    REQUIRE(converter.open(video->codecName, video->extradata));

    bool found = false;
    player::Packet packet;
    for (int i = 0; i < 8 && !found && demux.readNext(packet); ++i) {
        if (packet.kind != player::StreamKind::Video) continue;
        player::Packet converted;
        REQUIRE(converter.convert(packet, converted));
        REQUIRE(converted.data != nullptr);
        found = converted.data->find(std::string("\xB5\x00\x3C\x00\x01", 5)) != std::string::npos;
        if (found) {
            // The same bytes are what an explicit strip would remove, so the
            // preservation above is real and not a fixture without the SEI.
            CHECK(player::stripHevcHdr10PlusSei(*converted.data) != *converted.data);
        }
    }
    CHECK(found);
}
#endif
