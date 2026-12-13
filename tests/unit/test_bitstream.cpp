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
// Synthetic HEVC in AVCC form: a minimal hvcC (one VPS array, 4-byte NAL
// lengths) plus length-prefixed packets. There is no DV fixture, so the
// RPU/EL cases below are synthetic; HDR10+ uses the real fixture.
static std::vector<uint8_t> hevcExtradata() {
    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0A, 0x0B}; // VPS 32
    std::vector<uint8_t> ex(21, 0); // configurationVersion + profile bytes
    ex[0] = 1;
    ex.push_back(0xFC | 3);  // lengthSizeMinusOne = 3 -> 4-byte NAL lengths
    ex.push_back(1);         // numOfArrays
    ex.push_back(0x80 | 32); // array_completeness | NAL type 32
    ex.push_back(0x00);
    ex.push_back(0x01);      // numNalus
    ex.push_back(0x00);
    ex.push_back((uint8_t)vps.size());
    ex.insert(ex.end(), vps.begin(), vps.end());
    return ex;
}

static std::string avccPacket(const std::vector<std::vector<uint8_t>>& nals) {
    std::string out;
    for (const auto& n : nals) {
        const uint32_t size = (uint32_t)n.size();
        out.push_back((char)(size >> 24));
        out.push_back((char)(size >> 16));
        out.push_back((char)(size >> 8));
        out.push_back((char)size);
        out.append((const char*)n.data(), n.size());
    }
    return out;
}

static player::Packet videoPacket(const std::string& bytes, int64_t ptsNs) {
    player::Packet p;
    p.kind = player::StreamKind::Video;
    p.streamIndex = 0;
    p.ptsNs = ptsNs;
    p.dtsNs = ptsNs - 1000;
    p.durationNs = 40000;
    p.hasPts = true;
    p.hasDts = true;
    p.keyFrame = true;
    p.seq = 7;
    p.data = std::make_shared<const std::string>(bytes);
    return p;
}

// Independent Annex-B inventory: NAL types in stream order.
static std::vector<int> hevcNalTypes(const std::string& annexb) {
    std::vector<int> types;
    size_t pos = 0;
    while (true) {
        const size_t sc = annexb.find(std::string("\x00\x00\x01", 3), pos);
        if (sc == std::string::npos) break;
        const size_t header = sc + 3;
        if (header + 1 >= annexb.size()) break;
        types.push_back(((unsigned char)annexb[header] >> 1) & 0x3F);
        pos = header;
    }
    return types;
}

struct Hdr10PlusFixture {
    std::string codec;
    std::vector<uint8_t> extradata;
    std::vector<player::Packet> packets;
};

static bool loadHdr10PlusFixture(size_t packetCount, Hdr10PlusFixture& out) {
    std::string path;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/spike-hdr10plus.mp4";
        if (std::filesystem::exists(candidate)) {
            path = candidate;
            break;
        }
    }
    if (path.empty()) return false;
    player::Demuxer demux;
    std::string error;
    if (!demux.open(path, error)) return false;
    const player::StreamInfo* video = demux.findStream(player::StreamKind::Video);
    if (video == nullptr) return false;
    out.codec = video->codecName;
    out.extradata = video->extradata;
    player::Packet packet;
    while (out.packets.size() < packetCount && demux.readNext(packet)) {
        if (packet.kind == player::StreamKind::Video) out.packets.push_back(packet);
    }
    return !out.packets.empty();
}

static const char kHdr10PlusMarker[] = "\xB5\x00\x3C\x00\x01";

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
        found = converted.data->find(std::string(kHdr10PlusMarker, 5)) != std::string::npos;
        if (found) {
            // The same bytes are what an explicit strip would remove, so the
            // preservation above is real and not a fixture without the SEI.
            CHECK(player::stripHevcHdr10PlusSei(*converted.data) != *converted.data);
        }
        // Annex-B framing replaces length prefixes: growth is measurable.
        CHECK(converter.lastGrowthBytes() == (int64_t)converted.size() - (int64_t)packet.size());
    }
    CHECK(found);
}

TEST_CASE("annexb converter: reserved DV RPU/EL NALs are converted, not dropped") {
    player::AnnexBConverter converter;
    REQUIRE(converter.open("hevc", hevcExtradata()));
    CHECK(converter.lastGrowthBytes() == -1); // nothing converted yet
    const std::vector<uint8_t> idr = {0x26, 0x01, 0xAA, 0xBB}; // IDR_W_RADL 19
    const std::vector<uint8_t> rpu = {0x7C, 0x01, 0x11, 0x22}; // NAL 62
    const std::vector<uint8_t> el = {0x7E, 0x01, 0x33};        // NAL 63
    const player::Packet in = videoPacket(avccPacket({idr, rpu, el}), 5000);

    player::Packet out;
    REQUIRE(converter.convert(in, out));
    // Inventory: the bsf restores the VPS from extradata before the IRAP
    // slice and keeps both reserved DV NALs untouched.
    CHECK(hevcNalTypes(*out.data) == std::vector<int>{32, 19, 62, 63});
    CHECK(out.data->find(std::string("\x11\x22", 2)) != std::string::npos);
    CHECK(out.data->find(std::string("\x33", 1)) != std::string::npos);
    // Packet identity and timestamps survive conversion.
    CHECK(out.kind == in.kind);
    CHECK(out.streamIndex == in.streamIndex);
    CHECK(out.ptsNs == in.ptsNs);
    CHECK(out.dtsNs == in.dtsNs);
    CHECK(out.durationNs == in.durationNs);
    CHECK(out.hasPts == in.hasPts);
    CHECK(out.hasDts == in.hasDts);
    CHECK(out.keyFrame == in.keyFrame);
    CHECK(out.seq == in.seq);
    CHECK(converter.lastGrowthBytes() == (int64_t)out.size() - (int64_t)in.size());

    // The opt-in DV-off route still drops 62/63 when it is asked for.
    converter.setStripDolbyVision(true);
    player::Packet stripped;
    REQUIRE(converter.convert(in, stripped));
    CHECK(hevcNalTypes(*stripped.data) == std::vector<int>{32, 19});
    CHECK(stripped.data->find(std::string("\x11\x22", 2)) == std::string::npos);
    CHECK(stripped.data->find(std::string("\x33", 1)) == std::string::npos);
    CHECK(stripped.data->find(std::string("\xAA\xBB", 2)) != std::string::npos);
    CHECK(converter.lastGrowthBytes() < 0); // strip shrank the packet
}

TEST_CASE("annexb converter: strip policy and parameters survive reset") {
    Hdr10PlusFixture fixture;
    REQUIRE(loadHdr10PlusFixture(8, fixture));
    size_t target = fixture.packets.size();
    player::AnnexBConverter converter;
    REQUIRE(converter.open(fixture.codec, fixture.extradata));
    for (size_t i = 0; i < fixture.packets.size() && target == fixture.packets.size(); ++i) {
        player::Packet out;
        REQUIRE(converter.convert(fixture.packets[i], out));
        if (out.data->find(std::string(kHdr10PlusMarker, 5)) != std::string::npos) target = i;
    }
    REQUIRE(target < fixture.packets.size());
    const player::Packet& pkt = fixture.packets[target];

    // Preserve mode: the dynamic metadata is still in the elementary data.
    player::Packet kept;
    REQUIRE(converter.convert(pkt, kept));
    CHECK(kept.data->find(std::string(kHdr10PlusMarker, 5)) != std::string::npos);
    const int64_t keptGrowth = converter.lastGrowthBytes();
    CHECK(keptGrowth == (int64_t)kept.size() - (int64_t)pkt.size());

    // Opt-in strip: the SEI message is gone and the packet shrank by it.
    converter.setStripHdr10Plus(true);
    player::Packet dropped;
    REQUIRE(converter.convert(pkt, dropped));
    CHECK(dropped.data->find(std::string(kHdr10PlusMarker, 5)) == std::string::npos);
    const int64_t droppedGrowth = converter.lastGrowthBytes();
    CHECK(droppedGrowth == (int64_t)dropped.size() - (int64_t)pkt.size());
    CHECK(droppedGrowth < keptGrowth);

    // Reset keeps the stored codec/extradata and the strip policy.
    REQUIRE(converter.reset());
    CHECK(converter.active());
    CHECK(converter.lastGrowthBytes() == -1);
    player::Packet afterReset;
    REQUIRE(converter.convert(pkt, afterReset));
    CHECK(afterReset.data->find(std::string(kHdr10PlusMarker, 5)) == std::string::npos);
    CHECK(converter.lastGrowthBytes() == droppedGrowth);
}

TEST_CASE("annexb converter: reset after partial conversion is byte-identical") {
    Hdr10PlusFixture fixture;
    REQUIRE(loadHdr10PlusFixture(8, fixture));
    player::AnnexBConverter converter;
    REQUIRE(converter.open(fixture.codec, fixture.extradata));
    std::vector<std::string> before;
    for (const auto& p : fixture.packets) {
        player::Packet out;
        REQUIRE(converter.convert(p, out));
        before.push_back(*out.data);
    }
    bool hadHdr10Plus = false;
    for (const auto& b : before)
        hadHdr10Plus = hadHdr10Plus || b.find(std::string(kHdr10PlusMarker, 5)) != std::string::npos;
    CHECK(hadHdr10Plus);

    REQUIRE(converter.reset());
    CHECK(converter.active());
    for (size_t i = 0; i < fixture.packets.size(); ++i) {
        player::Packet out;
        REQUIRE(converter.convert(fixture.packets[i], out));
        CHECK(*out.data == before[i]); // same params -> same bytes, metadata included
    }
}

TEST_CASE("annexb converter: reset without a successful open fails honestly") {
    player::AnnexBConverter converter;
    CHECK_FALSE(converter.active());
    CHECK_FALSE(converter.reset());
    CHECK_FALSE(converter.active());
    CHECK(converter.lastGrowthBytes() == -1);
    CHECK_FALSE(converter.open("vp9", {})); // unsupported codec is refused
    CHECK_FALSE(converter.reset());
}

TEST_CASE("annexb converter: malformed input fails instead of passing bytes through") {
    player::AnnexBConverter converter;
    REQUIRE(converter.open("hevc", hevcExtradata()));

    // Declared NAL size runs past the end of the packet.
    std::string truncated("\x00\x00\x10\x00", 4);
    truncated.append(8, '\x00');
    player::Packet out;
    CHECK_FALSE(converter.convert(videoPacket(truncated, 0), out));
    CHECK(out.data == nullptr); // no partial output
    CHECK(converter.lastGrowthBytes() == -1);

    // An empty packet is not a flush request here, and must not be reported
    // as converted (FFmpeg would treat it as EOF and poison the context).
    player::Packet empty;
    empty.kind = player::StreamKind::Video;
    empty.data = std::make_shared<const std::string>();
    CHECK_FALSE(converter.convert(empty, out));

    // A rejected packet does not wedge the converter: valid input still works.
    player::Packet good;
    REQUIRE(converter.convert(videoPacket(avccPacket({{0x26, 0x01, 0xAA, 0xBB}}), 0), good));
    CHECK(hevcNalTypes(*good.data) == std::vector<int>{32, 19});
}

TEST_CASE("annexb converter: ambiguous framing is refused, never passed through") {
    // No codec configuration proves the framing, so bytes that happen to open
    // 00 00 01 cannot be classified: refuse instead of converting or handing
    // them downstream as Annex-B.
    player::AnnexBConverter converter;
    CHECK_FALSE(converter.open("hevc", {}));
    CHECK_FALSE(converter.active());
    CHECK_FALSE(converter.reset());

    // Two length-prefixed NALs without hvcC: the first length is 256, so the
    // packet opens 00 00 01 00 and "looks like" Annex-B.
    const std::string avcc = avccPacket({std::vector<uint8_t>(256, 0x11), {0x26, 0x01, 0xAA}});
    CHECK(avcc.compare(0, 4, std::string("\x00\x00\x01\x00", 4)) == 0);
    player::Packet out;
    CHECK_FALSE(converter.convert(videoPacket(avcc, 0), out));
    CHECK(out.data == nullptr);
    CHECK(converter.lastGrowthBytes() == -1);

    // Extradata that is neither hvcC (configurationVersion 1) nor start-code
    // parameter sets proves nothing either.
    CHECK_FALSE(converter.open("hevc", {0x02, 0x03, 0x04}));
    CHECK_FALSE(converter.active());
}

TEST_CASE("annexb converter: explicit Annex-B framing is validated and passed through") {
    // Annex-B parameter sets in the container configuration prove the stream
    // already carries start codes.
    const std::vector<uint8_t> annexbConfig = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0A, 0x0B};
    player::AnnexBConverter converter;
    REQUIRE(converter.open("hevc", annexbConfig));
    CHECK(converter.active());

    const std::vector<uint8_t> vps = {0x40, 0x01, 0x0A, 0x0B};
    const std::vector<uint8_t> idr = {0x26, 0x01, 0xAA, 0xBB};
    const std::string annexb = nal(vps) + nal(idr);
    const player::Packet in = videoPacket(annexb, 5000);
    player::Packet out;
    REQUIRE(converter.convert(in, out));
    CHECK(*out.data == annexb); // unchanged bytes, no re-framing
    CHECK(converter.lastGrowthBytes() == 0);
    CHECK(hevcNalTypes(*out.data) == std::vector<int>{32, 19});
    CHECK(out.kind == in.kind);
    CHECK(out.ptsNs == in.ptsNs);
    CHECK(out.dtsNs == in.dtsNs);
    CHECK(out.seq == in.seq);
    CHECK(out.keyFrame == in.keyFrame);

    // A packet that is not a complete Annex-B unit is refused, not forwarded.
    player::Packet bad;
    CHECK_FALSE(converter.convert(videoPacket(avccPacket({{0x26, 0x01, 0xAA}}), 0), bad));
    CHECK(bad.data == nullptr);
    CHECK_FALSE(converter.convert(videoPacket(std::string("\x00\x00\x01", 3), 0), bad));

    // The opt-in strip policies still apply on the pass-through route.
    converter.setStripDolbyVision(true);
    const std::string withRpu = nal({0x26, 0x01, 0xAA}) + nal({0x7C, 0x01, 0x11});
    player::Packet stripped;
    REQUIRE(converter.convert(videoPacket(withRpu, 0), stripped));
    CHECK(stripped.data->find(std::string("\x11", 1)) == std::string::npos);
    CHECK(converter.lastGrowthBytes() < 0);
}
#endif
