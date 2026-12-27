#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "player/demuxer.hpp"
#include "player/subtitle_decoder.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {
std::string fixturePath(const std::string& name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                   std::string("../tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/" + name;
        if (std::filesystem::exists(cand)) return cand;
    }
    return "";
}
} // namespace

TEST_CASE("subtitle decoder: ASS stream packets -> text chunks with cue timing") {
    const std::string path = fixturePath("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(path, err));
    const auto* sub = d.findStream(player::StreamKind::Subtitle);
    REQUIRE(sub != nullptr);
    CHECK(sub->codecName == "ass");

    player::SubtitleDecoder dec;
    REQUIRE(dec.open(*sub, err));
    CHECK_FALSE(dec.isBitmapCodec());

    std::vector<player::SubtitleTextChunk> chunks;
    std::vector<player::SubtitleBitmapRect> bitmaps;
    player::Packet p;
    while (d.readNext(p)) {
        if (p.kind != player::StreamKind::Subtitle || p.streamIndex != sub->index) continue;
        player::DecodedSubtitle out;
        REQUIRE(dec.decode(p, out));
        for (auto& c : out.text) chunks.push_back(std::move(c));
        for (auto& b : out.bitmaps) bitmaps.push_back(std::move(b));
    }
    for (const auto& c : chunks)
        std::printf("sub chunk start=%lld dur=%lld ass=%.80s\n", (long long)c.startMs,
                    (long long)c.durationMs, c.ass.c_str());
    CHECK(bitmaps.empty());
    REQUIRE(chunks.size() >= 2);
    bool sawBottom = false, sawTop = false;
    for (const auto& c : chunks) {
        if (c.ass.find("BOTTOMCUE") != std::string::npos) {
            sawBottom = true;
            CHECK(c.startMs >= 300);
            CHECK(c.startMs <= 800);
            CHECK(c.durationMs >= 1500);
        }
        if (c.ass.find("TOPCUE") != std::string::npos) {
            sawTop = true;
            CHECK(c.startMs >= 2800);
            CHECK(c.startMs <= 3300);
            CHECK(c.durationMs >= 2000);
        }
    }
    CHECK(sawBottom);
    CHECK(sawTop);
    CHECK(dec.packetsDecoded() >= 2);
}

// PGS stays explicitly UNQUALIFIED: spike-pgs.mkv cannot be authored in-box
// (tools/make-subs-fixtures.sh header: ffmpeg ships a pgssub decoder but no
// encoder), so the bitmap rect -> RGBA path has no required fixture. This is
// a visible skip, never coverage; `unit --no-skip` turns the missing fixture
// into a failure. Do not claim bitmap/PGS support until the fixture lands.
TEST_CASE("subtitle decoder: PGS bitmap path is unqualified (requires spike-pgs.mkv)" *
          doctest::skip(fixturePath("spike-pgs.mkv").empty())) {
    const std::string path = fixturePath("spike-pgs.mkv");
    REQUIRE_MESSAGE(!path.empty(), "spike-pgs.mkv required: see tools/make-subs-fixtures.sh");
    MESSAGE("PGS bitmap path unqualified until a required fixture exists");
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(path, err));
    const auto* sub = d.findStream(player::StreamKind::Subtitle);
    REQUIRE(sub != nullptr);
    player::SubtitleDecoder dec;
    REQUIRE(dec.open(*sub, err));
    CHECK(dec.isBitmapCodec());
    bool sawBitmap = false;
    player::Packet p;
    while (d.readNext(p)) {
        if (p.kind != player::StreamKind::Subtitle || p.streamIndex != sub->index) continue;
        player::DecodedSubtitle out;
        REQUIRE(dec.decode(p, out));
        for (const auto& b : out.bitmaps) {
            CHECK(b.w > 0);
            CHECK(b.h > 0);
            CHECK(b.rgba.size() == (size_t)b.w * (size_t)b.h * 4u);
            long nonzeroAlpha = 0;
            for (size_t i = 3; i < b.rgba.size(); i += 4)
                if (b.rgba[i] > 0) nonzeroAlpha++;
            CHECK(nonzeroAlpha > 0);
            sawBitmap = true;
        }
    }
    CHECK(sawBitmap);
}

#ifdef SILO_HAVE_LIBASS
extern "C" {
#include <ass/ass.h>
}
#include <fstream>
#include <sstream>

TEST_CASE("subtitle decoder: chunks fed via ass_process_chunk render cues") {
    const std::string path = fixturePath("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(path, err));
    const auto* sub = d.findStream(player::StreamKind::Subtitle);
    REQUIRE(sub != nullptr);
    player::SubtitleDecoder dec;
    REQUIRE(dec.open(*sub, err));

    ASS_Library* lib = ass_library_init();
    REQUIRE(lib != nullptr);
    {
        const std::string fontPath = fixturePath("DejaVuSans.ttf");
        REQUIRE_FALSE(fontPath.empty());
        std::ifstream fontFile(fontPath, std::ios::binary);
        std::string fontData((std::istreambuf_iterator<char>(fontFile)), std::istreambuf_iterator<char>());
        REQUIRE(!fontData.empty());
        ass_add_font(lib, "DejaVu Sans", fontData.data(), (int)fontData.size());
    }
    ASS_Renderer* ren = ass_renderer_init(lib);
    REQUIRE(ren != nullptr);
    ass_set_frame_size(ren, 1920, 1080);
    ass_set_fonts(ren, nullptr, "sans-serif", 0, nullptr, 1);
    ASS_Track* track = ass_new_track(lib);
    REQUIRE(track != nullptr);
    if (!sub->extradata.empty())
        ass_process_codec_private(track, (const char*)sub->extradata.data(), (int)sub->extradata.size());



    // NOTE: never ass_flush_events() here -- it discards ALL buffered
    // events (libass semantics; Kodi calls it only on seek). The chunk
    // format "RO,Layer,Style,..." is the Matroska block format Kodi
    // feeds verbatim from demuxer packets (DVDSubtitlesLibass::DecodeDemuxPkt).
    int textChunks = 0;
    player::Packet p;
    while (d.readNext(p)) {
        if (p.kind != player::StreamKind::Subtitle) continue;
        player::DecodedSubtitle out;
        REQUIRE(dec.decode(p, out));
        for (const auto& c : out.text) {
            ass_process_chunk(track, c.ass.data(), (int)c.ass.size(), c.startMs, c.durationMs);
            textChunks++;
        }
    }
    CHECK(textChunks >= 2);
    // Regression guard for the flush misconception: events must survive.
    CHECK(track->n_events >= 2);
    std::printf("process_chunk track: events=%d PlayRes=%dx%d\n", track->n_events, track->PlayResX,
                track->PlayResY);
    for (long long now : {1300LL, 4000LL}) {
        int changed = 0;
        ASS_Image* img = ass_render_frame(ren, track, now, &changed);
        int count = 0;
        for (ASS_Image* im = img; im; im = im->next) count++;
        std::printf("process_chunk render t=%lld images=%d changed=%d\n", now, count, changed);
        CHECK(count >= 1);
    }
    ass_free_track(track);
    ass_renderer_done(ren);
    ass_library_done(lib);
}
#endif // SILO_HAVE_LIBASS

TEST_CASE("subtitle decoder: SRT file packets -> libass chunks with cues") {
    const std::string path = fixturePath("spike.srt");
    REQUIRE_FALSE(path.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(path, err));
    const auto* sub = d.findStream(player::StreamKind::Subtitle);
    REQUIRE(sub != nullptr);
    player::SubtitleDecoder dec;
    REQUIRE(dec.open(*sub, err));
    CHECK_FALSE(dec.isBitmapCodec());
    bool sawBottom = false, sawTop = false;
    player::Packet p;
    while (d.readNext(p)) {
        if (p.kind != player::StreamKind::Subtitle) continue;
        player::DecodedSubtitle out;
        REQUIRE(dec.decode(p, out));
        for (const auto& c : out.text) {
            std::printf("srt chunk start=%lld dur=%lld ass=%.80s\n", (long long)c.startMs,
                        (long long)c.durationMs, c.ass.c_str());
            // Chunks must be ass_process_chunk format, never raw Dialogue lines.
            CHECK(c.ass.compare(0, 9, "Dialogue:") != 0);
            if (c.ass.find("BOTTOMCUE") != std::string::npos) sawBottom = true;
            if (c.ass.find("TOPCUE") != std::string::npos) sawTop = true;
        }
    }
    CHECK(sawBottom);
    CHECK(sawTop);
}

TEST_CASE("subtitle decoder: WebVTT/SSA stream packets -> libass chunks with cues") {
    // Both fixtures are committed; a missing one is a broken checkout, not a pass.
    for (const char* fixture : {"spike-webvtt.mkv", "spike-ssa.mkv"}) {
        const std::string path = fixturePath(fixture);
        REQUIRE_MESSAGE(!path.empty(), "missing fixture ", fixture, " (run tools/make-subs-fixtures.sh)");
        player::Demuxer d;
        std::string err;
        REQUIRE(d.open(path, err));
        const auto* sub = d.findStream(player::StreamKind::Subtitle);
        REQUIRE(sub != nullptr);
        player::SubtitleDecoder dec;
        REQUIRE(dec.open(*sub, err));
        CHECK_FALSE(dec.isBitmapCodec());
        bool sawBottom = false, sawTop = false;
        player::Packet p;
        while (d.readNext(p)) {
            if (p.kind != player::StreamKind::Subtitle) continue;
            player::DecodedSubtitle out;
            REQUIRE(dec.decode(p, out));
            for (const auto& c : out.text) {
                std::printf("%s chunk start=%lld dur=%lld ass=%.80s\n", fixture,
                            (long long)c.startMs, (long long)c.durationMs, c.ass.c_str());
                CHECK(c.ass.compare(0, 9, "Dialogue:") != 0);
                if (c.ass.find("BOTTOMCUE") != std::string::npos) sawBottom = true;
                if (c.ass.find("TOPCUE") != std::string::npos) sawTop = true;
            }
        }
        CHECK(sawBottom);
        CHECK(sawTop);
    }
}

TEST_CASE("subtitle decoder: HDMV PGS show, clear, replacement, and canvas scaling") {
    auto pushBE16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x >> 8));
        v.push_back(static_cast<uint8_t>(x & 0xff));
    };
    auto pushBE24 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(static_cast<uint8_t>((x >> 16) & 0xff));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xff));
        v.push_back(static_cast<uint8_t>(x & 0xff));
    };
    auto addSeg = [&](std::vector<uint8_t>& v, uint8_t type, const std::vector<uint8_t>& body) {
        v.push_back(type);
        pushBE16(v, static_cast<uint16_t>(body.size()));
        v.insert(v.end(), body.begin(), body.end());
    };

    auto makeShow = [&](uint16_t x, uint16_t y, uint16_t compNum) {
        std::vector<uint8_t> ds;
        std::vector<uint8_t> pcs;
        pushBE16(pcs, 1920);
        pushBE16(pcs, 1080);
        pcs.push_back(0x10);
        pushBE16(pcs, compNum);
        pcs.push_back(0x80);
        pcs.push_back(0);
        pcs.push_back(0);
        pcs.push_back(1);
        pushBE16(pcs, 0);
        pcs.push_back(0);
        pcs.push_back(0);
        pushBE16(pcs, x);
        pushBE16(pcs, y);
        addSeg(ds, 0x16, pcs);
        std::vector<uint8_t> wds = {1, 0};
        pushBE16(wds, x);
        pushBE16(wds, y);
        pushBE16(wds, 4);
        pushBE16(wds, 2);
        addSeg(ds, 0x17, wds);
        addSeg(ds, 0x14, {0, 0, 1, 235, 128, 128, 255});
        std::vector<uint8_t> rle = {1, 1, 1, 1, 0, 0, 1, 1, 1, 1, 0, 0};
        std::vector<uint8_t> ods;
        pushBE16(ods, 0);
        ods.push_back(0);
        ods.push_back(0xC0);
        pushBE24(ods, static_cast<uint32_t>(4 + rle.size()));
        pushBE16(ods, 4);
        pushBE16(ods, 2);
        ods.insert(ods.end(), rle.begin(), rle.end());
        addSeg(ds, 0x15, ods);
        addSeg(ds, 0x80, {});
        return ds;
    };
    auto makeClear = [&](uint16_t compNum) {
        std::vector<uint8_t> clr;
        std::vector<uint8_t> pcs;
        pushBE16(pcs, 1920);
        pushBE16(pcs, 1080);
        pcs.push_back(0x10);
        pushBE16(pcs, compNum);
        pcs.push_back(0x00);
        pcs.push_back(0);
        pcs.push_back(0);
        pcs.push_back(0);
        addSeg(clr, 0x16, pcs);
        addSeg(clr, 0x80, {});
        return clr;
    };

    player::StreamInfo stream;
    stream.index = 6;
    stream.kind = player::StreamKind::Subtitle;
    stream.codecName = "hdmv_pgs_subtitle";
    // MKV headers typically omit PGS dimensions (0x0); decoder learns 1920x1080 from PCS.
    stream.width = 0;
    stream.height = 0;

    player::SubtitleDecoder dec;
    std::string err;
    REQUIRE(dec.open(stream, err));
    CHECK(dec.isBitmapCodec());

    auto makePkt = [&](const std::vector<uint8_t>& bytes, int64_t ptsMs) {
        player::Packet p;
        p.kind = player::StreamKind::Subtitle;
        p.streamIndex = 6;
        p.hasPts = true;
        p.ptsNs = ptsMs * 1000000LL;
        p.hasDts = true;
        p.dtsNs = p.ptsNs;
        p.durationNs = 0;
        p.data = std::make_shared<std::string>(reinterpret_cast<const char*>(bytes.data()),
                                               bytes.size());
        return p;
    };

    player::DecodedSubtitle showOut;
    REQUIRE(dec.decode(makePkt(makeShow(500, 900, 0), 10000), showOut));
    CHECK(showOut.replacesBitmap);
    CHECK_FALSE(showOut.clearsBitmap);
    CHECK(showOut.clearMs == 10000);
    REQUIRE(showOut.bitmaps.size() == 1);
    CHECK(showOut.bitmaps[0].startMs == 10000);
    CHECK(showOut.bitmaps[0].durationMs == 30000);
    CHECK(showOut.bitmaps[0].sourceWidth == 1920);
    CHECK(showOut.bitmaps[0].sourceHeight == 1080);

    player::DecodedSubtitle clearOut;
    REQUIRE(dec.decode(makePkt(makeClear(1), 13000), clearOut));
    CHECK(clearOut.clearsBitmap);
    CHECK(clearOut.clearMs == 13000);
    CHECK(clearOut.bitmaps.empty());
}

#endif // SILO_HAVE_FFMPEG
