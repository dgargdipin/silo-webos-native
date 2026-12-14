#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>

#include <libavutil/avutil.h>
#include <libavutil/dovi_meta.h>
#include <string>
#include <vector>

#include "player/artifact_hash.hpp"
#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/load_payload.hpp"
#include "player/playback_core.hpp" // planPlaybackRoute: the artwork inventory's route

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

// A committed fixture by name, or empty when none of the candidate roots has it.
std::string timelineFixture(const char* name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/" + name;
        if (std::filesystem::exists(cand)) return cand;
    }
    return {};
}

// Elapsed presentation timestamps of the first `count` video packets, in read
// order: exactly what the player feeds the pipeline and what a position is made
// of.
std::vector<int64_t> firstVideoElapsedNs(player::Demuxer& d, int count) {
    std::vector<int64_t> out;
    player::Packet p;
    for (int guard = 0; guard < 4000 && (int)out.size() < count && d.readNext(p); ++guard)
        if (p.kind == player::StreamKind::Video && p.hasPts) out.push_back(p.ptsNs);
    return out;
}

} // namespace

// Astra H9: a container can start its timeline anywhere (an MPEG-TS service
// carries its PTS wherever the multiplexer put it), while duration is elapsed
// time. ts-shifted.ts is ts-clear.ts muxed with -output_ts_offset 300, i.e. the
// same media on a timeline 300 s later — the shape that made a 45 s fixture
// report a verified position of 301.62 s, past the watched threshold. Regenerate
// both with FFmpeg (7.x):
//   ffmpeg -f lavfi -i testsrc2=size=160x120:rate=10:duration=12 \
//          -f lavfi -i sine=frequency=440:duration=12:sample_rate=44100 \
//          -map 0:v -map 1:a -c:v libx264 -preset ultrafast -crf 34 \
//          -pix_fmt yuv420p -g 10 -c:a aac -b:a 48k -ac 1 \
//          -muxdelay 0 -muxpreload 0 ts-clear.ts
//   ... and the same command with -output_ts_offset 300 ts-shifted.ts
TEST_CASE("demuxer: a shifted MPEG-TS reports the same elapsed positions as the unshifted one") {
    const std::string clearPath = timelineFixture("ts-clear.ts");
    const std::string shiftedPath = timelineFixture("ts-shifted.ts");
    REQUIRE_MESSAGE(!clearPath.empty(), "missing fixture ts-clear.ts");
    REQUIRE_MESSAGE(!shiftedPath.empty(), "missing fixture ts-shifted.ts");
    player::Demuxer clear;
    player::Demuxer shifted;
    std::string err;
    REQUIRE_MESSAGE(clear.open(clearPath, err), err);
    REQUIRE_MESSAGE(shifted.open(shiftedPath, err), err);
    // Both are the same 12 s content, and both are MPEG-TS with the same streams.
    REQUIRE(clear.findStream(player::StreamKind::Video) != nullptr);
    REQUIRE(shifted.findStream(player::StreamKind::Video) != nullptr);
    CHECK(std::llabs(clear.durationNs() - shifted.durationNs()) < 1000000000LL);

    const std::vector<int64_t> plain = firstVideoElapsedNs(clear, 20);
    const std::vector<int64_t> offset = firstVideoElapsedNs(shifted, 20);
    REQUIRE(plain.size() == 20);
    REQUIRE(offset.size() == plain.size());
    // The equal elapsed positions are the whole point: the two files differ only
    // by the container's own origin, so every position agrees to within the
    // container's microsecond rounding.
    for (size_t i = 0; i < plain.size(); ++i)
        CHECK_MESSAGE(std::llabs(plain[i] - offset[i]) <= 1000000LL,
                      "packet " << i << ": clear " << plain[i] << " vs shifted " << offset[i]);
    // And the shifted file really is shifted: its origin is the 300 s the muxer
    // wrote, which is what the elapsed values were measured from.
    CHECK_FALSE(shifted.timeOrigin().negative);
    CHECK(shifted.timeOrigin().known);
    CHECK(std::llabs(shifted.timeOrigin().ns - 300 * 1000000000LL) < 1000000000LL);
    // No discontinuity was invented to get there.
    CHECK(shifted.timelineJumps() == 0);
    CHECK(clear.timelineJumps() == 0);
}

TEST_CASE("demuxer: a nonzero time origin is normalised at the boundary, never carried into a position") {
    const std::string shiftedPath = timelineFixture("ts-shifted.ts");
    REQUIRE_MESSAGE(!shiftedPath.empty(), "missing fixture ts-shifted.ts");
    player::Demuxer d;
    std::string err;
    REQUIRE_MESSAGE(d.open(shiftedPath, err), err);
    REQUIRE(d.durationNs() > 0);
    const player::TimeOrigin origin = d.timeOrigin();
    REQUIRE(origin.known);

    // Every packet is on the elapsed timeline: a 12 s movie cannot have a
    // position 300 s in, which is what the raw container timestamps carried.
    player::Packet p;
    int video = 0, audio = 0;
    while (d.readNext(p)) {
        const int64_t elapsed = p.hasPts ? p.ptsNs : p.dtsNs;
        // The container's own microsecond rounding can put a packet a few ns
        // before the origin it declared; nothing larger than that belongs to the
        // start of a 12 s movie.
        CHECK(elapsed >= -1000000LL);
        CHECK_MESSAGE(elapsed <= d.durationNs() + 1000000000LL,
                      "packet at " << elapsed << " ns is outside the movie");
        if (p.kind == player::StreamKind::Video) {
            ++video;
            if (video == 1) CHECK(elapsed < 1000000000LL); // the movie starts at 0
        }
        if (p.kind == player::StreamKind::Audio && audio++ == 0)
            CHECK(elapsed < 1000000000LL);
    }
    CHECK(video > 0);
    CHECK(audio > 0);
    // One origin for the whole attempt, so the A/V offset survives it.
    int64_t container = 0;
    REQUIRE(origin.toContainer(0, container));
    CHECK(container == origin.ns);
}

TEST_CASE("demuxer: a seek target in elapsed units round-trips through the demux timeline exactly") {
    const std::string shiftedPath = timelineFixture("ts-shifted.ts");
    REQUIRE_MESSAGE(!shiftedPath.empty(), "missing fixture ts-shifted.ts");
    player::Demuxer d;
    std::string err;
    REQUIRE_MESSAGE(d.open(shiftedPath, err), err);
    const player::TimeOrigin origin = d.timeOrigin();
    REQUIRE(origin.known);
    const int64_t S = 1000000000LL;
    // Exact inverse both ways at the values a viewer uses, so a seek target in
    // elapsed units is the same instant as its container timestamp.
    for (const int64_t elapsed : std::initializer_list<int64_t>{0, 6 * S, d.durationNs()}) {
        int64_t container = 0;
        int64_t back = -1;
        REQUIRE(origin.toContainer(elapsed, container));
        REQUIRE(origin.toElapsed(container, back));
        CHECK(back == elapsed);
    }

    // The real seek uses that conversion: 6 s of elapsed movie lands 6 s in,
    // never at the container's 306 s.
    REQUIRE(d.seekToNs(6 * S));
    player::Packet p;
    bool landed = false;
    for (int guard = 0; guard < 200 && !landed && d.readNext(p); ++guard)
        landed = p.kind == player::StreamKind::Video && p.hasPts;
    REQUIRE(landed);
    CHECK_MESSAGE(p.ptsNs <= 6 * S + S, "landed at " << p.ptsNs << " for a 6 s target");
    CHECK_MESSAGE(p.ptsNs >= 6 * S - 3 * S, "landed at " << p.ptsNs << " for a 6 s target");
    // A seek re-establishes the read position: the step across it is not a
    // container discontinuity.
    CHECK(d.timelineJumps() == 0);
}

TEST_CASE("demuxer: a negative time origin is normalised, not clamped to zero silently") {
    int64_t elapsed = 0;
    int64_t container = 0;
    // A source whose first timestamp is -2 s: the attempt's own origin is where
    // it starts, so the movie's first frame is 0 and its second is 0.5 s -- not
    // both clamped to 0, and not published as -1.5 s.
    const player::TimeOrigin negative{-2 * 1000000000LL, true, true};
    CHECK(negative.negative);
    REQUIRE(negative.toElapsed(-2 * 1000000000LL, elapsed));
    CHECK(elapsed == 0);
    REQUIRE(negative.toElapsed(-1500000000LL, elapsed));
    CHECK(elapsed == 500000000LL);
    REQUIRE(negative.toContainer(500000000LL, container));
    CHECK(container == -1500000000LL);

    // A container that declares no origin at all is not shifted: elapsed is the
    // container value, and the absence of an origin stays visible.
    const player::TimeOrigin undeclared{};
    CHECK_FALSE(undeclared.known);
    REQUIRE(undeclared.toElapsed(1234, elapsed));
    CHECK(elapsed == 1234);

    // A value that cannot be represented is refused, never wrapped into a
    // position on the far side of the int64 range.
    CHECK_FALSE(negative.toElapsed(INT64_MAX, elapsed));
    const player::TimeOrigin later{2 * 1000000000LL, true, false};
    CHECK_FALSE(later.toContainer(INT64_MAX, container));
    CHECK_FALSE(later.toElapsed(INT64_MIN + 1, elapsed));

    // Chapters follow the same origin: a chapter 1 s before a -2 s start is the
    // movie's 1 s, while one before the timeline is refused as evidence.
    std::vector<player::RawChapter> refused;
    const std::vector<player::Chapter> chapters = player::loadChapters(
        {{1, 1000000000, -1000000000LL, 0, "cold open"},
         {1, 1000000000, -3000000000LL, -2000000000LL, "pre-roll"}},
        &refused, negative);
    // The -2 s source's own chapters: one at -1 s is the movie's 1 s (kept, with
    // the leading chapter the player expects at 0), and one before the source
    // starts has no position in it at all.
    REQUIRE(chapters.size() == 2);
    CHECK(chapters[0].startNs == 0);
    CHECK(chapters[1].startNs == 1000000000LL);
    CHECK(chapters[1].endNs == 2000000000LL);
    REQUIRE(refused.size() == 1);
    CHECK(refused[0].title == "pre-roll");
}

TEST_CASE("loadChapters: chapters use the elapsed timeline the position uses") {
    const int64_t S = 1000000000LL;
    // A container whose timeline starts at 300 s, as an MPEG-TS service does.
    const player::TimeOrigin origin{300 * S, true, false};
    const std::vector<player::Chapter> chapters = player::loadChapters(
        {{1, 1000, 300000, 360000, "Opening"}, {1, 1000, 360000, 420000, "Main"}}, nullptr,
        origin);
    REQUIRE(chapters.size() == 2);
    // Elapsed, like every position: chapter 1 at 00:00, chapter 2 one minute in.
    CHECK(chapters[0].startNs == 0);
    CHECK(chapters[0].endNs == 60 * S);
    CHECK(chapters[1].startNs == 60 * S);
    CHECK(chapters[1].endNs == 120 * S);

    // A chapter before the attempt's timeline has no position in the movie: it
    // is refused and reported, not clamped onto 0.
    std::vector<player::RawChapter> refused;
    const std::vector<player::Chapter> partial = player::loadChapters(
        {{1, 1000, 290000, 300000, "Pre-roll"}, {1, 1000, 300000, 360000, "Opening"}}, &refused,
        origin);
    REQUIRE(partial.size() == 1);
    CHECK(partial[0].startNs == 0);
    REQUIRE(refused.size() == 1);
    CHECK(refused[0].title == "Pre-roll");
}

TEST_CASE("demuxer: a container discontinuity is reported as evidence, never absorbed") {
    const int64_t S = 1000000000LL;
    using player::TimelineStep;
    // The rule: a video/audio stream's decode timestamps advance by about one
    // packet at a time, so a step backwards -- or one much larger than the
    // packet it follows -- is a container-timeline jump. The first packet on a
    // stream has nothing to compare with.
    CHECK_FALSE(player::containerTimelineStep(false, 0, 0, 5 * S).discontinuity);
    CHECK(player::containerTimelineStep(true, 5 * S, 100000000LL, 5 * S + 100000000LL) ==
          TimelineStep{false, 100000000LL});
    CHECK(player::containerTimelineStep(true, 5 * S, 100000000LL, 4 * S) ==
          TimelineStep{true, -1 * S}); // backwards
    CHECK(player::containerTimelineStep(true, 5 * S, 100000000LL, 7 * S).discontinuity); // jumped
    CHECK_FALSE(player::containerTimelineStep(true, 5 * S, 0, 5 * S + 900000000LL).discontinuity);
    CHECK(player::containerTimelineStep(true, 5 * S, 0, 5 * S + 2 * S).discontinuity);

    // The core's adapter-boundary rule: a position outside the movie's own
    // timeline is not a position in it (unknown duration bounds nothing).
    CHECK(player::elapsedInFileRange(0, 40 * S, S));
    CHECK(player::elapsedInFileRange(41 * S, 40 * S, S));
    CHECK_FALSE(player::elapsedInFileRange(45 * S, 40 * S, S));
    CHECK_FALSE(player::elapsedInFileRange(-2 * S, 40 * S, S));
    CHECK(player::elapsedInFileRange(301 * S, 0, S));

    // A real spliced stream: the shifted and clear fixtures concatenated, so the
    // container's timeline jumps at the join. That is visible evidence with its
    // own numbers, and the elapsed timeline carries the jump instead of being
    // rebased underneath the positions already published.
    const std::string clearPath = timelineFixture("ts-clear.ts");
    const std::string shiftedPath = timelineFixture("ts-shifted.ts");
    REQUIRE_FALSE(clearPath.empty());
    REQUIRE_FALSE(shiftedPath.empty());
    const std::filesystem::path splicePath =
        std::filesystem::temp_directory_path() / "silo-demuxer-timeline-splice.ts";
    {
        std::ofstream out(splicePath, std::ios::binary);
        REQUIRE(out);
        for (const std::string& part : {shiftedPath, clearPath}) {
            std::ifstream in(part, std::ios::binary);
            REQUIRE(in);
            out << in.rdbuf();
        }
    }
    player::Demuxer spliced;
    std::string err;
    const bool opened = spliced.open(splicePath.string(), err);
    std::filesystem::remove(splicePath);
    REQUIRE_MESSAGE(opened, err);
    player::Packet p;
    int64_t maxElapsedNs = 0;
    while (spliced.readNext(p))
        if (p.hasPts && p.ptsNs > maxElapsedNs) maxElapsedNs = p.ptsNs;
    CHECK_MESSAGE(spliced.timelineJumps() > 0, "a spliced timeline was absorbed silently");
    // The step is hours, not media, and it names the stream it happened on.
    CHECK(std::llabs(spliced.lastTimelineJump().jumpNs) > 3600 * S);
    CHECK(spliced.lastTimelineJump().streamIndex >= 0);
    CHECK(spliced.lastTimelineJump().containerNs > 0);
    // Not rebased: the movie after the join reads as hours in, not back at 0.
    CHECK(maxElapsedNs > 3600 * S);
}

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
    REQUIRE_MESSAGE(d.open(fixturePath, err), err);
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

TEST_CASE("demuxer: codec-matrix fixtures inventory") {
    // fixture -> expected (video codec, audio codec). All are committed, so a
    // missing one fails instead of silently passing; regenerate with
    // tools/make-codec-fixtures.sh (on-TV smoke uses the same fixtures).
    const struct { const char* file; const char* video; const char* audio; } kMatrix[] = {
        {"spike-vp9.mkv", "vp9", "aac"},     {"spike-av1.mkv", "av1", "aac"},
        {"spike-ac3.mkv", "h264", "ac3"},    {"spike-eac3.mkv", "h264", "eac3"},
        {"spike-opus.mkv", "h264", "opus"},  {"spike-mp3.mkv", "h264", "mp3"},
        {"spike-dts.mkv", "h264", "dts"},    {"spike-truehd.mkv", "h264", "truehd"},
    };
    for (const auto& row : kMatrix) {
        std::string path;
        for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
            std::string cand = base + "/" + row.file;
            if (std::filesystem::exists(cand)) { path = cand; break; }
        }
        REQUIRE_MESSAGE(!path.empty(), "missing codec fixture ", row.file,
                        " (run tools/make-codec-fixtures.sh)");
        player::Demuxer d;
        std::string err;
        REQUIRE(d.open(path, err));
        const auto* v = d.findStream(player::StreamKind::Video);
        const auto* a = d.findStream(player::StreamKind::Audio);
        REQUIRE(v != nullptr);
        REQUIRE(a != nullptr);
        CHECK(v->codecName == row.video);
        CHECK(a->codecName == row.audio);
        CHECK(player::pipelineCodecName(v->codecName) != "");
        // truehd has no ms_codecMap entry in Kodi either (no direct
        // Starfish passthrough name) -- demux-only until transcode path.
        if (a->codecName != "truehd") CHECK(player::pipelineCodecName(a->codecName) != "");
        int packets = 0;
        player::Packet p;
        while (d.readNext(p)) packets++;
        CHECK(packets > 0);
    }
}

// Adapted from Kodi TestDVDDemuxUtils (GPL-2.0-or-later,
// xbmc/cores/VideoPlayer/DVDDemuxers/test/TestDVDDemuxUtils.cpp
// @ eb23114): same chapter table/semantics, AVChapter -> RawChapter,
// milliseconds -> nanoseconds, gtest -> doctest.
TEST_CASE("loadChapters: Kodi DVDDemuxUtils table") {
    const int64_t S = 1000000000LL;
    using player::Chapter;
    using player::RawChapter;
    const struct { std::vector<RawChapter> in; std::vector<Chapter> want; } kCases[] = {
        {{{1, 1, 0, 1, "A"}, {1, 1, 1, 2, "B"}}, {{0, 1 * S, "A"}, {1 * S, 2 * S, "B"}}},
        {{{1, 1000, 0, 10000, "A"}, {20, 500, 250, 500, "B"}}, {{0, 10 * S, "A"}, {10 * S, 20 * S, "B"}}},
        {{{1, 1, 0, 11, "A"}, {1, 1, 10, 20, "B"}}, {{0, 11 * S, "A"}, {10 * S, 20 * S, "B"}}},
        {{{1, 1, 0, 0, "A"}, {1, 1, 10, 10, "B"}}, {{0, 0, "A"}, {10 * S, 10 * S, "B"}}},
        {{{1, 1, 0, 0, "A"}, {1, 1, 10, 0, "B"}}, {{0, 0, "A"}, {10 * S, 0, "B"}}},
        {{{1, 1, 10, 20, "B"}, {1, 1, 0, 10, "A"}}, {{0, 10 * S, "A"}, {10 * S, 20 * S, "B"}}},
        {{{1, 1, 1, 2, "A"}}, {{0, 0, ""}, {1 * S, 2 * S, "A"}}},
    };
    for (const auto& c : kCases) CHECK(player::loadChapters(c.in) == c.want);
    CHECK(player::loadChapters({}).empty());
}

TEST_CASE("loadChapters: long starts rescale exactly, never through an overflow") {
    const int64_t S = 1000000000LL;
    using player::Chapter;
    // Matroska stores chapter timestamps in nanoseconds, so `start * num * 1e9`
    // overflowed int64 and a 60 s chapter landed at 4.66 s (Astra P0).
    const std::vector<Chapter> minute =
        player::loadChapters({{1, 1000000000, 60 * S, 120 * S, "Credits"}});
    REQUIRE(minute.size() == 2); // leading synthesized chapter at 0
    CHECK(minute[1].startNs == 60 * S);
    CHECK(minute[1].endNs == 120 * S);
    CHECK(minute[1].name == "Credits");

    // A four-hour film's last chapter, in nanoseconds and in milliseconds.
    const std::vector<Chapter> hours = player::loadChapters(
        {{1, 1000000000, 0, 14400 * S, "One"}, {1, 1000000000, 10800 * S, 14400 * S, "Last"}});
    REQUIRE(hours.size() == 2);
    CHECK(hours[1].startNs == 10800 * S);
    CHECK(hours[1].endNs == 14400 * S);
    const std::vector<Chapter> millis = player::loadChapters(
        {{1, 1000, 0, 14400000, "A"}, {1, 1000, 10800000, 14400000, "Last"}});
    REQUIRE(millis.size() == 2);
    CHECK(millis[1].startNs == 10800 * S);
    CHECK(millis[1].endNs == 14400 * S);

    // Matroska's usual 1/1000 time base with a two-hour chapter start.
    const std::vector<Chapter> twoHours = player::loadChapters({{1, 1000, 7200000, 7200000, "Cue"}});
    REQUIRE(twoHours.size() == 2);
    CHECK(twoHours[1].startNs == 7200 * S);
    CHECK(twoHours[1].endNs == 7200 * S); // zero length kept, not invented
}

TEST_CASE("loadChapters: refuses a chapter whose timestamp cannot be represented") {
    using player::Chapter;
    using player::RawChapter;
    std::vector<RawChapter> refused;
    const std::vector<RawChapter> input = {
        {1, 1, 0, 10, "Good"},                    // valid
        {1, 1, -1, 10, "Negative start"},          // before the timeline starts
        {1, 1, 10, -5, "Negative end"},            // end before zero
        {1, 1, INT64_MAX, INT64_MAX, "Huge"},     // 9.2e18 s: overflows nanoseconds
        {1, 0, 10, 20, "Zero denominator"},        // invalid time base
        {1, 1000000000, 45 * 1000000000LL, 50 * 1000000000LL, "Survivor"},
    };
    const std::vector<Chapter> out = player::loadChapters(input, &refused);
    // The two good chapters survive, in start order, with the leading 0 chapter.
    const std::vector<Chapter> want = {{0, 10 * 1000000000LL, "Good"},
                                      {45 * 1000000000LL, 50 * 1000000000LL, "Survivor"}};
    CHECK(out == want);
    // Explicit evidence: the refused entries are reported, not silently wrong.
    REQUIRE(refused.size() == 4);
    CHECK(refused[0].title == "Negative start");
    CHECK(refused[1].title == "Negative end");
    CHECK(refused[2].title == "Huge");
    CHECK(refused[3].title == "Zero denominator");
    CHECK(refused[2].start == INT64_MAX);

    // An absent end is not a bad timestamp: FFmpeg stores AV_NOPTS_VALUE for
    // chapters whose end the container does not record, so the chapter stays
    // with endNs 0 ("no end known") instead of being refused.
    std::vector<RawChapter> openRefused;
    const std::vector<Chapter> openEnded = player::loadChapters(
        {{1, 1000000000, 600 * 1000000000LL, AV_NOPTS_VALUE, "Open"}}, &openRefused);
    const std::vector<Chapter> openWant = {{0, 0, ""},
                                           {600 * 1000000000LL, 0, "Open"}};
    CHECK(openEnded == openWant);
    CHECK(openRefused.empty());
}

TEST_CASE("pickFpsRateScale: avg preferred, r_frame_rate fallback (VP9/AV1)") {
    using player::pickFpsRateScale;
    CHECK(pickFpsRateScale(15, 1, 30, 1) == player::FpsRateScale{15, 1});
    CHECK(pickFpsRateScale(0, 0, 15, 1) == player::FpsRateScale{15, 1});
    CHECK(pickFpsRateScale(0, 1, 24000, 1001) == player::FpsRateScale{24000, 1001});
    CHECK(pickFpsRateScale(0, 0, 0, 0) == player::FpsRateScale{0, 0});
}

TEST_CASE("hasDolbyVisionTag: dvhe/dvh1 only") {
    CHECK(player::hasDolbyVisionTag("dvhe"));
    CHECK(player::hasDolbyVisionTag("dvh1"));
    CHECK(!player::hasDolbyVisionTag("hvc1"));
    CHECK(!player::hasDolbyVisionTag("hev1"));
    CHECK(!player::hasDolbyVisionTag(""));
}

TEST_CASE("demuxer: parseDoviConfig reads AVDOVIDecoderConfigurationRecord") {
    // Real record layout comes from libavutil/dovi_meta.h; build one
    // through the struct so the test tracks FFmpeg's bitfield layout.
    AVDOVIDecoderConfigurationRecord rec{};
    rec.dv_version_major = 1;
    rec.dv_version_minor = 0;
    rec.dv_profile = 8;
    rec.dv_level = 6;
    rec.rpu_present_flag = 1;
    rec.el_present_flag = 0;
    rec.bl_present_flag = 1;
    rec.dv_bl_signal_compatibility_id = 1;
    std::vector<uint8_t> bytes(sizeof(rec));
    std::memcpy(bytes.data(), &rec, sizeof(rec));
    const player::DoviConfig c = player::parseDoviConfig(bytes.data(), bytes.size());
    CHECK(c.profile == 8);
    CHECK(c.level == 6);
    CHECK(c.rpuPresent);
    CHECK(!c.elPresent);
    CHECK(c.blPresent);
    CHECK(c.blSignalCompatibilityId == 1);
    // Malformed/absent records stay unresolved (profile -1), never crash.
    CHECK(player::parseDoviConfig(nullptr, 0).profile == -1);
    CHECK(player::parseDoviConfig(bytes.data(), 3).profile == -1);
}

TEST_CASE("demuxer: classifyDovi accepts real tuples and rejects ambiguity") {
    using player::DoviRoute;
    auto rec = [](int profile, bool bl, bool el, bool rpu, int ccid) {
        player::DoviConfig c;
        c.profile = profile; c.blPresent = bl; c.elPresent = el;
        c.rpuPresent = rpu; c.blSignalCompatibilityId = ccid;
        return c;
    };
    // P5 (DV-only), P7 single-track dual, P8.1, P8.4, P10.0, P10.1.
    CHECK(player::classifyDovi(rec(5, true, false, true, 0), "hevc", 1) == DoviRoute::DvOnly);
    CHECK(player::classifyDovi(rec(7, true, true, true, 6), "hevc", 1) == DoviRoute::Native);
    CHECK(player::classifyDovi(rec(8, true, false, true, 1), "hevc", 1) == DoviRoute::Native);
    CHECK(player::classifyDovi(rec(8, true, false, true, 4), "hevc", 1) == DoviRoute::Native);
    CHECK(player::classifyDovi(rec(10, true, false, true, 0), "av1", 1) == DoviRoute::DvOnly);
    CHECK(player::classifyDovi(rec(10, true, false, true, 1), "av1", 1) == DoviRoute::Native);
    // Mismatched codec/profile pairs, missing metadata, P8 with EL,
    // unsupported ccid, and separate EL track are all rejected.
    CHECK(player::classifyDovi(rec(8, true, false, true, 1), "av1", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(10, true, false, true, 1), "hevc", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(8, true, false, false, 1), "hevc", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(8, true, true, true, 1), "hevc", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(8, true, false, true, 6), "hevc", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(7, true, true, true, 6), "hevc", 2) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(7, true, false, true, 6), "hevc", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(7, true, true, true, 0), "hevc", 1) == DoviRoute::None);
    CHECK(player::classifyDovi(rec(5, true, false, true, 1), "hevc", 1) == DoviRoute::None);
}

TEST_CASE("demuxer: video dedupe compares exact decode order, never reordered pts") {
    using player::DecodeOrder;
    // File position is exact and wins over dts.
    CHECK(player::compareDecodeOrder(100, true, 500, 200, true, 900) == DecodeOrder::Before);
    CHECK(player::compareDecodeOrder(300, true, 100, 200, true, 900) == DecodeOrder::After);
    // No position: dts is the exact fallback.
    CHECK(player::compareDecodeOrder(-1, true, 100, -1, true, 200) == DecodeOrder::Before);
    CHECK(player::compareDecodeOrder(-1, true, 300, -1, true, 200) == DecodeOrder::After);
    // Neither side exact: unknown, never a pts guess (B-frames reorder pts).
    CHECK(player::compareDecodeOrder(-1, false, 0, -1, false, 0) == DecodeOrder::Unknown);
    CHECK(player::compareDecodeOrder(-1, true, 100, -1, false, 0) == DecodeOrder::Unknown);
    CHECK(player::compareDecodeOrder(-1, false, 0, 100, true, 200) == DecodeOrder::Unknown);
}

TEST_CASE("demuxer: arming dedupe rejects a cursor with no exact key") {
    // Nothing was returned on this track: nothing to deduplicate.
    CHECK_FALSE(player::dedupeArmDecision(false, -1, false).active);
    CHECK_FALSE(player::dedupeArmDecision(false, -1, false).ambiguous);
    // Position or dts is enough to order re-read packets.
    CHECK(player::dedupeArmDecision(true, 100, false).active);
    CHECK_FALSE(player::dedupeArmDecision(true, 100, false).ambiguous);
    CHECK(player::dedupeArmDecision(true, -1, true).active);
    // Neither key: arming would silently return duplicates, so it is
    // rejected as ambiguous when arming.
    const player::DedupeArm ambiguous = player::dedupeArmDecision(true, -1, false);
    CHECK_FALSE(ambiguous.active);
    CHECK(ambiguous.ambiguous);
}

#ifdef SILO_HAVE_FFMPEG
TEST_CASE("demuxer: video dedupe after a backward seek drops already-returned packets") {
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    std::vector<std::pair<int64_t, int64_t>> seen; // (pts, dts) of the first 20 video packets
    const auto readPrefix = [&](player::Demuxer& d) {
        seen.clear();
        player::Packet p;
        while (seen.size() < 20 && d.readNext(p))
            if (p.kind == player::StreamKind::Video) seen.emplace_back(p.ptsNs, p.dtsNs);
        REQUIRE(seen.size() == 20);
    };
    const auto isSeen = [&](const player::Packet& q) {
        for (const auto& s : seen)
            if (s.first == q.ptsNs && s.second == q.dtsNs) return true;
        return false;
    };
    const auto firstVideoAfterSeek = [](player::Demuxer& d, player::Packet& out) {
        bool found = false;
        while (!found && d.readNext(out)) found = out.kind == player::StreamKind::Video;
        return found;
    };
    {
        // Contrast: without dedupe the backward seek re-reads an already
        // returned packet (what the switch must not duplicate).
        player::Demuxer d;
        std::string err;
        REQUIRE(d.open(fixturePath, err));
        readPrefix(d);
        REQUIRE(d.seekToNs(0));
        player::Packet p;
        REQUIRE(firstVideoAfterSeek(d, p));
        CHECK(isSeen(p));
    }
    {
        // Armed dedupe skips the already-returned prefix in decode order.
        player::Demuxer d;
        std::string err;
        REQUIRE(d.open(fixturePath, err));
        readPrefix(d);
        REQUIRE(d.seekToNs(0));
        const player::StreamInfo* video = d.findStream(player::StreamKind::Video);
        REQUIRE(video);
        d.armVideoDedupe(video->index);
        player::Packet p;
        REQUIRE(firstVideoAfterSeek(d, p));
        CHECK_FALSE(isSeen(p));
    }
    {
        // The cursor belongs to the selected track: arming for a track that
        // returned nothing must not dedupe the video stream from another
        // track's cursor.
        player::Demuxer d;
        std::string err;
        REQUIRE(d.open(fixturePath, err));
        readPrefix(d);
        int otherTrack = -1;
        for (const auto& s : d.streams())
            if (s.kind != player::StreamKind::Video) { otherTrack = s.index; break; }
        REQUIRE(otherTrack >= 0);
        REQUIRE(d.seekToNs(0));
        d.armVideoDedupe(otherTrack);
        player::Packet p;
        REQUIRE(firstVideoAfterSeek(d, p));
        CHECK(isSeen(p));
    }
}

TEST_CASE("demuxer: source hash reads the opened descriptor and rewinds") {
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(fixturePath, err));
    player::Sha256 expected;
    {
        std::ifstream in(fixturePath, std::ios::binary);
        REQUIRE(in);
        std::array<char, 4096> buf{};
        while (in) {
            in.read(buf.data(), buf.size());
            expected.update(buf.data(), static_cast<size_t>(in.gcount()));
        }
    }
    CHECK(d.sourceSha256() == player::Sha256::hex(expected.finish()));
    // The hash read rewound to the pre-hash position: packets still read.
    player::Packet p;
    REQUIRE(d.readNext(p));
    REQUIRE(d.readNext(p));
    // Closed demuxer: no descriptor to hash.
    d.close();
    CHECK(d.sourceSha256().empty());
}

TEST_CASE("demuxer: stream language, title, disposition and role") {
    // Both fixtures are committed, so the asserted values are container facts,
    // not values this test produced: spike-hdr10.mp4 tags both tracks "und"
    // (MP4 mdhd, untagged), spike-clear.mkv marks only its first audio track
    // default (Matroska FlagDefault). A fixture with a real language, a track
    // title and commentary/forced flags belongs to the M3 fixture packet.
    const auto fixture = [](const char* name) {
        for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
            std::string cand = base + "/" + name;
            if (std::filesystem::exists(cand)) return cand;
        }
        return std::string();
    };
    {
        const std::string path = fixture("spike-hdr10.mp4");
        REQUIRE_FALSE(path.empty());
        player::Demuxer d;
        std::string err;
        REQUIRE_MESSAGE(d.open(path, err), err);
        REQUIRE(d.findStream(player::StreamKind::Video) != nullptr);
        REQUIRE(d.findStream(player::StreamKind::Audio) != nullptr);
        for (const auto& s : d.streams()) {
            CHECK(s.language == "und"); // mdhd language of an untagged track
            CHECK(s.title.empty());
            CHECK(s.defaultTrack);
            CHECK_FALSE(s.forced);
            CHECK_FALSE(s.commentary);
            CHECK_FALSE(s.hearingImpaired);
            CHECK(s.role == player::StreamRole::Main);
        }
    }
    {
        const std::string path = fixture("spike-clear.mkv");
        REQUIRE_FALSE(path.empty());
        player::Demuxer d;
        std::string err;
        REQUIRE_MESSAGE(d.open(path, err), err);
        const player::StreamInfo* video = d.findStream(player::StreamKind::Video);
        REQUIRE(video != nullptr);
        CHECK_FALSE(video->defaultTrack);
        std::vector<const player::StreamInfo*> audio;
        for (const auto& s : d.streams()) {
            CHECK(s.language.empty()); // Matroska track with no Language element
            CHECK(s.title.empty());    // no track Name element (handler_name only)
            CHECK_FALSE(s.forced);
            CHECK_FALSE(s.commentary);
            CHECK_FALSE(s.hearingImpaired);
            CHECK(s.role == player::StreamRole::Main);
            if (s.kind == player::StreamKind::Audio) audio.push_back(&s);
        }
        REQUIRE(audio.size() >= 2);
        CHECK(audio[0]->defaultTrack);
        CHECK_FALSE(audio[1]->defaultTrack);
    }
}

TEST_CASE("demuxer: an MP4 cover image is not a second video track") {
    // Committed pair with identical H.264/AAC content: the control, and the
    // same file with a 640x360 mjpeg cover appended as stream 2 with
    // AV_DISPOSITION_ATTACHED_PIC. Generated with ffmpeg 9:
    //   ffmpeg -f lavfi -i testsrc2=size=320x180:rate=15:duration=2
    //          -f lavfi -i sine=frequency=440:duration=2:sample_rate=44100
    //          -map 0:v -map 1:a -c:v libx264 -pix_fmt yuv420p -c:a aac -b:a 64k
    //          mp4-cover-control.mp4
    //   ffmpeg -i mp4-cover-control.mp4 -i cover.jpg -map 0 -map 1 -c copy
    //          -disposition:v:1 attached_pic mp4-cover-artwork.mp4
    const std::string path = timelineFixture("mp4-cover-artwork.mp4");
    REQUIRE_MESSAGE(!path.empty(), "run the fixture commands above");
    player::Demuxer d;
    std::string err;
    REQUIRE_MESSAGE(d.open(path, err), err);
    REQUIRE(d.streams().size() == 3);
    // Source stream indexes survive: a selection made by index still names the
    // stream the container stores, so audio/subtitle indexes cannot shift.
    for (size_t i = 0; i < d.streams().size(); ++i) CHECK(d.streams()[i].index == (int)i);

    const player::StreamInfo& artwork = d.streams()[2];
    CHECK(artwork.attachedPic);
    CHECK(artwork.codecName == "mjpeg");
    CHECK(artwork.kind != player::StreamKind::Video);

    const player::StreamInfo* video = d.findStream(player::StreamKind::Video);
    REQUIRE(video != nullptr);
    CHECK(video->index == 0);
    CHECK(video->codecName == "h264");
    CHECK(video->width == 320);
    CHECK(video->height == 180);
    CHECK_FALSE(video->attachedPic);
    REQUIRE(d.streams()[1].kind == player::StreamKind::Audio);
    CHECK(d.streams()[1].codecName == "aac");

    // Artwork contributes no media: if the container still hands its cover out
    // as a packet, it is classified as neither video nor audio, so no lane can
    // ever feed it as the picture.
    player::Packet p;
    int videoPackets = 0, audioPackets = 0;
    while (d.readNext(p)) {
        if (p.streamIndex == artwork.index) {
            CHECK(p.kind != player::StreamKind::Video);
            CHECK(p.kind != player::StreamKind::Audio);
            continue;
        }
        if (p.kind == player::StreamKind::Video) ++videoPackets;
        if (p.kind == player::StreamKind::Audio) ++audioPackets;
    }
    CHECK(videoPackets > 0);
    CHECK(audioPackets > 0);
}

TEST_CASE("demuxer: a cover image never changes the chosen codec or resolution") {
    const std::string controlPath = timelineFixture("mp4-cover-control.mp4");
    const std::string artworkPath = timelineFixture("mp4-cover-artwork.mp4");
    REQUIRE_MESSAGE(!controlPath.empty(), "mp4-cover-control.mp4 missing");
    REQUIRE_MESSAGE(!artworkPath.empty(), "mp4-cover-artwork.mp4 missing");
    player::Demuxer control;
    player::Demuxer artwork;
    std::string err;
    REQUIRE_MESSAGE(control.open(controlPath, err), err);
    REQUIRE_MESSAGE(artwork.open(artworkPath, err), err);

    const player::RoutePlan plain = player::planPlaybackRoute(control);
    const player::RoutePlan withArt = player::planPlaybackRoute(artwork);
    // The control routes; the cover image neither refuses it nor substitutes
    // the picture the firmware is configured for.
    CHECK(plain.playable());
    CHECK(withArt.playable());
    CHECK(withArt.disposition == plain.disposition);
    CHECK(withArt.videoStreamIndex == plain.videoStreamIndex);
    CHECK(withArt.videoSourceCodec == plain.videoSourceCodec);
    CHECK(withArt.videoCodec == plain.videoCodec);
    CHECK(withArt.width == plain.width);
    CHECK(withArt.height == plain.height);
    CHECK(withArt.fpsRate == plain.fpsRate);
    CHECK(withArt.fpsScale == plain.fpsScale);
    CHECK(withArt.needAnnexB == plain.needAnnexB);
    CHECK(withArt.audio.streamIndex == plain.audio.streamIndex);
    CHECK(withArt.error.empty());
}

TEST_CASE("demuxer: classifyStreamRole keeps flagged tracks off the programme") {
    using player::StreamRole;
    CHECK(player::classifyStreamRole(false, false) == StreamRole::Main);
    CHECK(player::classifyStreamRole(true, false) == StreamRole::Commentary);
    CHECK(player::classifyStreamRole(false, true) == StreamRole::HearingImpaired);
    // A visual-impaired track describes the picture: it is never the programme
    // an automatic audio selection falls back to.
    CHECK(player::classifyStreamRole(false, false, true) == StreamRole::AudioDescription);
    CHECK(player::classifyStreamRole(false, true, true) == StreamRole::AudioDescription);
    CHECK(player::classifyStreamRole(true, false, true) == StreamRole::Commentary);
    // Both flags: commentary is the difference the chooser must show.
    CHECK(player::classifyStreamRole(true, true) == StreamRole::Commentary);
}

TEST_CASE("demuxer: cancellation aborts open, probe/read and seek") {
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    player::Demuxer d;
    std::string err;
    // Already cancelled: the attempt is abandoned instead of waiting for the
    // source, and the failure is classified as cancellation, not a fault.
    CHECK_FALSE(d.open(fixturePath, err, [] { return true; }));
    CHECK(d.errorClass() == player::DemuxError::Cancelled);
    CHECK_FALSE(d.isOpen());
    // Cancellation belongs to one attempt: the next open is unaffected.
    std::atomic<bool> cancel{false};
    REQUIRE(d.open(fixturePath, err, [&] { return cancel.load(); }));
    player::Packet p;
    REQUIRE(d.readNext(p));
    cancel.store(true);
    CHECK_FALSE(d.readNext(p));
    CHECK(d.errorClass() == player::DemuxError::Cancelled);
    CHECK_FALSE(d.eof()); // cancelled, not a clean end of input
    CHECK_FALSE(d.seekToNs(0));
    CHECK(d.errorClass() == player::DemuxError::Cancelled);
    // A later open without a predicate is not stuck cancelled.
    REQUIRE(d.open(fixturePath, err));
    CHECK(d.readNext(p));
    CHECK(d.errorClass() == player::DemuxError::None);
}

TEST_CASE("demuxer: metadata probe that cannot rewind fails open") {
    // A raw H.264 elementary stream has no timestamp index to seek in
    // (FFmpeg's raw demuxer has no read_seek and builds no index), so the
    // frame probe can read packets but cannot rewind to the start. open()
    // must fail with a classified error: continuing would silently start
    // playback mid-stream.
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    std::string elementary;
    {
        player::Demuxer source;
        std::string err;
        REQUIRE_MESSAGE(source.open(fixturePath, err), err);
        const player::StreamInfo* video = source.findStream(player::StreamKind::Video);
        REQUIRE(video != nullptr);
        player::AnnexBConverter converter;
        REQUIRE(converter.open(video->codecName, video->extradata));
        player::Packet p;
        int videoPackets = 0;
        while (videoPackets < 40 && source.readNext(p)) {
            if (p.kind != player::StreamKind::Video) continue;
            player::Packet converted;
            REQUIRE(converter.convert(p, converted));
            elementary += *converted.data;
            videoPackets++;
        }
        REQUIRE(videoPackets > 0);
    }
    const std::filesystem::path rawPath =
        std::filesystem::temp_directory_path() / "silo-demuxer-probe-rewind.h264";
    {
        std::ofstream out(rawPath, std::ios::binary);
        REQUIRE(out);
        out.write(elementary.data(), (std::streamsize)elementary.size());
    }
    player::Demuxer raw;
    std::string err;
    const bool opened = raw.open(rawPath.string(), err);
    std::filesystem::remove(rawPath);
    CHECK_MESSAGE(!opened, err);
    CHECK(raw.errorClass() == player::DemuxError::ProbeRewind);
    CHECK(err.find("restore the read position") != std::string::npos);
}

TEST_CASE("demuxer: reuse after close does not inherit stream selection") {
    std::string fixturePath;
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) { fixturePath = cand; break; }
    }
    REQUIRE_FALSE(fixturePath.empty());
    player::Demuxer d;
    std::string err;
    REQUIRE_MESSAGE(d.open(fixturePath, err), err);
    std::set<int> audioIndexes;
    for (const auto& s : d.streams())
        if (s.kind == player::StreamKind::Audio) audioIndexes.insert(s.index);
    REQUIRE(audioIndexes.size() >= 2);
    const int selected = *audioIndexes.rbegin();
    d.selectAudioStream(selected);
    player::Packet p;
    int selectedPackets = 0;
    for (int i = 0; i < 300 && d.readNext(p); ++i) {
        if (p.kind != player::StreamKind::Audio) continue;
        CHECK(p.streamIndex == selected);
        selectedPackets++;
    }
    CHECK(selectedPackets > 0);

    // The selection belonged to the closed attempt: the reopened demuxer
    // produces every audio track again.
    d.close();
    REQUIRE(d.open(fixturePath, err));
    std::set<int> seen;
    int guard = 0;
    while (seen.size() < audioIndexes.size() && guard++ < 400 && d.readNext(p))
        if (p.kind == player::StreamKind::Audio) seen.insert(p.streamIndex);
    CHECK(seen == audioIndexes);
}
#endif
