#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <filesystem>
#include <string>
#include <vector>

#include "player/bitstream.hpp"
#include "player/demuxer.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

TEST_CASE("demuxer: spike fixture inventory + packets + seek") {
    player::Demuxer d;
    std::string err;
    // Fixture path: compile-def may bake a Docker-only absolute path
    // (/src/...); fall back to repo-relative locations.
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    REQUIRE(d.open(fixturePath, err));
    const auto* v = d.findStream(player::StreamKind::Video);
    REQUIRE(v != nullptr);
    CHECK(v->codecName == "h264");
    CHECK(v->width == 320);
    CHECK(v->height == 180);
    int audioCount = 0;
    int subCount = 0;
    for (const auto& s : d.streams()) {
        if (s.kind == player::StreamKind::Audio) {
            audioCount++;
            CHECK(s.codecName == "aac");
        }
        if (s.kind == player::StreamKind::Subtitle) subCount++;
    }
    CHECK(audioCount >= 2);
    CHECK(subCount >= 1);
    CHECK(d.durationNs() > 0);

    int videoPackets = 0, audioPackets = 0, subPackets = 0;
    int64_t lastVideoPts = -1;
    bool monotonic = true;
    bool sawSubText = false;
    player::Packet p;
    while (d.readNext(p)) {
        REQUIRE(p.data != nullptr);
        CHECK(p.size() > 0);
        if (p.kind == player::StreamKind::Video) {
            videoPackets++;
            if (p.hasPts) {
                if (p.ptsNs < lastVideoPts) monotonic = false;
                lastVideoPts = p.ptsNs;
            }
        } else if (p.kind == player::StreamKind::Audio) {
            audioPackets++;
        } else if (p.kind == player::StreamKind::Subtitle) {
            subPackets++;
            if (p.data->find("TOPCUE") != std::string::npos) sawSubText = true;
        }
    }
    CHECK(d.eof());
    CHECK(videoPackets > 0);
    CHECK(audioPackets > 0);
    CHECK(subPackets > 0);
    CHECK(monotonic);
    CHECK(sawSubText);

    // Seek back near start: next video packet must be early again.
    REQUIRE(d.seekToNs(500000000LL));
    bool foundEarlyVideo = false;
    for (int i = 0; i < 200 && d.readNext(p); ++i) {
        if (p.kind == player::StreamKind::Video) {
            foundEarlyVideo = p.feedPtsNs() < 1500000000LL;
            break;
        }
    }
    CHECK(foundEarlyVideo);
}

#endif // SILO_HAVE_FFMPEG

#ifdef SILO_HAVE_FFMPEG
TEST_CASE("annexb converter: first video packet gains Annex-B start codes") {
    player::Demuxer d;
    std::string err;
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    REQUIRE(d.open(fixturePath, err));
    const auto* v = d.findStream(player::StreamKind::Video);
    REQUIRE(v != nullptr);
    player::AnnexBConverter conv;
    REQUIRE(conv.open(v->codecName, v->extradata));
    player::Packet p;
    bool done = false;
    while (!done && d.readNext(p)) {
        if (p.kind != player::StreamKind::Video) continue;
        player::Packet out;
        REQUIRE(conv.convert(p, out));
        REQUIRE(out.data != nullptr);
        CHECK(out.size() > 0);
        // Annex-B: starts with 0x00000001 (or 0x000001) start code.
        const auto& b = *out.data;
        bool hasStart = b.size() >= 4 && (unsigned char)b[0] == 0 && (unsigned char)b[1] == 0 &&
                        (unsigned char)b[2] == 0 && (unsigned char)b[3] == 1;
        CHECK(hasStart);
        CHECK(out.ptsNs == p.ptsNs);
        done = true;
    }
    CHECK(done);
}
#endif

#ifdef SILO_HAVE_LIBASS
extern "C" {
#include <ass/ass.h>
}
#include <cstdio>
#include <fstream>
#include <sstream>

TEST_CASE("libass probe: parse spike.ass + render cue frames") {
    std::string path;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike.ass";
        if (std::filesystem::exists(cand)) { path = cand; break; }
    }
    REQUIRE_FALSE(path.empty());
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    std::string data = ss.str();
    ASS_Library* lib = ass_library_init();
    REQUIRE(lib != nullptr);
    {
        std::string fontPath;
        for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
            std::string cand = base + "/DejaVuSans.ttf";
            if (std::filesystem::exists(cand)) { fontPath = cand; break; }
        }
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
    ASS_Track* track = ass_read_memory(lib, (char*)data.data(), data.size(), nullptr);
    REQUIRE(track != nullptr);
    std::printf("libass probe: events=%d PlayRes=%dx%d\n", track->n_events, track->PlayResX, track->PlayResY);
    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event* ev = &track->events[i];
        std::printf("  event[%d] start=%lld end=%lld layer=%d style=%d text=%.40s\n", i,
                    (long long)ev->Start, (long long)(ev->Start + ev->Duration), ev->Layer, ev->Style, ev->Text ? ev->Text : "(null)");
    }
    for (long long now : {500LL, 1300LL}) {
        int changed = 0;
        ASS_Image* img = ass_render_frame(ren, track, now, &changed);
        int count = 0;
        long nonzero = 0;
        for (ASS_Image* im = img; im; im = im->next) {
            count++;
            if (im->bitmap) {
                for (int i = 0; i < im->w * im->h; ++i)
                    if (im->bitmap[i]) nonzero++;
            }
            std::printf("  t=%lld img w=%d h=%d dst=%d,%d stride=%d nonzero=%ld\n",
                        now, im->w, im->h, im->dst_x, im->dst_y, im->stride, nonzero);
        }
        std::printf("libass probe t=%lld images=%d changed=%d\n", now, count, changed);
        CHECK(count >= 1);
    }
    ass_free_track(track);
    ass_renderer_done(ren);
    ass_library_done(lib);
}
#endif

#ifdef SILO_HAVE_FFMPEG
TEST_CASE("demuxer: HDR10 fixture colour + mastering metadata") {
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-hdr10.mp4";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(fixturePath, err));
    const auto* v = d.findStream(player::StreamKind::Video);
    REQUIRE(v != nullptr);
    std::printf("hdr probe: codec=%s prim=%d trc=%d space=%d range=%d hasPrim=%d hasLum=%d hasCL=%d maxCLL=%d\n",
                v->codecName.c_str(), v->colorPrimaries, v->colorTransfer, v->colorSpace, v->colorRange,
                (int)v->hasMasteringPrimaries, (int)v->hasMasteringLuminance, (int)v->hasContentLight, v->maxCLL);
    CHECK(v->codecName == "hevc");
    CHECK(v->colorTransfer == 16); // smpte2084 PQ
    CHECK(v->colorPrimaries == 9); CHECK(v->hasContentLight);
}
#endif

#ifdef SILO_HAVE_FFMPEG
TEST_CASE("demuxer: selectAudioStream filters other audio tracks") {
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(fixturePath, err));
    std::vector<int> audioIdx;
    for (const auto& s : d.streams())
        if (s.kind == player::StreamKind::Audio) audioIdx.push_back(s.index);
    REQUIRE(audioIdx.size() >= 2);
    d.selectAudioStream(audioIdx[1]);
    player::Packet p;
    int audio = 0, video = 0;
    while (d.readNext(p)) {
        if (p.kind == player::StreamKind::Audio) {
            audio++;
            CHECK(p.streamIndex == audioIdx[1]);
        }
        if (p.kind == player::StreamKind::Video) video++;
    }
    CHECK(audio > 0);
    CHECK(video > 0);
    CHECK(d.eof());
}
#endif
