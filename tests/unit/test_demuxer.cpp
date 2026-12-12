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
