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

#endif // SILO_HAVE_FFMPEG
