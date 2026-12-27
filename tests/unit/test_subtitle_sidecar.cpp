#include <doctest.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "player/subtitle_sidecar.hpp"

namespace {

// A temporary directory the test owns, so sidecar discovery is exercised
// against the same layout a downloaded file has (movie.mkv + movie.srt).
struct TempDir {
    std::filesystem::path path;

    TempDir() {
        static std::atomic<int> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("silo-sidecar-" + std::to_string(++counter));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    std::string write(const std::string& name, const std::string& contents) const {
        const std::filesystem::path file = path / name;
        std::ofstream out(file, std::ios::binary);
        out << contents;
        out.close();
        return file.string();
    }
};

const char* kSrt =
    "1\n"
    "00:00:01,000 --> 00:00:03,000\n"
    "<i>first</i> line\nsecond line\n"
    "\n"
    "2\n"
    "00:00:04,500 --> 00:00:06,000\n"
    "later cue\n";

} // namespace

TEST_CASE("subtitle sidecar: an srt next to the media file is found by name") {
    TempDir dir;
    const std::string media = dir.write("movie.mkv", "");
    CHECK_FALSE(player::findSubtitleSidecar(media).has_value());
    const std::string sidecar = dir.write("movie.srt", kSrt);
    const auto found = player::findSubtitleSidecar(media);
    REQUIRE(found.has_value());
    CHECK(*found == sidecar);
    // A different stem is a different file: never guessed.
    CHECK_FALSE(player::findSubtitleSidecar(dir.write("other.mkv", "")).has_value());
}

TEST_CASE("subtitle sidecar: srt cues become ass dialogue chunks with their own timing") {
    TempDir dir;
    const std::string path = dir.write("spike-sidecar.srt", kSrt);
    player::SubtitleSidecar sidecar;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    REQUIRE(player::loadSrtSidecar(path, sidecar, error, detail));
    CHECK(error == player::SubtitleError::None);
    REQUIRE(sidecar.cues.size() == 2);

    CHECK(sidecar.cues[0].startMs == 1000);
    CHECK(sidecar.cues[0].durationMs == 2000);
    // Newlines and inline tags survive as ASS, so libass renders the emphasis
    // instead of printing "<i>" into the picture.
    CHECK(sidecar.cues[0].ass.find("{\\i1}first{\\i0}") != std::string::npos);
    CHECK(sidecar.cues[0].ass.find("\\Nsecond line") != std::string::npos);
    CHECK(sidecar.cues[0].ass.find("Default") != std::string::npos);

    CHECK(sidecar.cues[1].startMs == 4500);
    CHECK(sidecar.cues[1].durationMs == 1500);
}

TEST_CASE("subtitle sidecar: malformed or oversized input is classified") {
    player::SubtitleSidecar sidecar;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;

    // A cue that ends before it starts cannot be placed.
    CHECK_FALSE(player::parseSrt("1\n00:00:05,000 --> 00:00:01,000\nearly\n", "bad.srt", sidecar,
                                 error, detail));
    CHECK(error == player::SubtitleError::Malformed);
    CHECK_FALSE(detail.empty());

    // Text outside a cue is not a subtitle document.
    CHECK_FALSE(player::parseSrt("not a subtitle at all\n", "bad.srt", sidecar, error, detail));
    CHECK(error == player::SubtitleError::Malformed);

    // A file with no cue can never be reported as "loaded, empty".
    CHECK_FALSE(player::parseSrt("1\n00:00:01,000 --> 00:00:00,000\n\n", "bad.srt", sidecar, error,
                                 detail));
    CHECK(error == player::SubtitleError::Malformed);

    // Beyond the bound: refused as oversized, never truncated.
    player::SidecarLimits limits;
    limits.maxFileBytes = 8;
    CHECK_FALSE(player::parseSrt(kSrt, "big.srt", sidecar, error, detail, limits));
    CHECK(error == player::SubtitleError::Oversized);

    limits = player::SidecarLimits{};
    limits.maxCues = 1;
    CHECK_FALSE(player::parseSrt(kSrt, "many.srt", sidecar, error, detail, limits));
    CHECK(error == player::SubtitleError::Oversized);

    // A missing file is reported, not treated as an empty subtitle track.
    CHECK_FALSE(player::loadSrtSidecar("/nonexistent/never.srt", sidecar, error, detail));
    CHECK(error == player::SubtitleError::Malformed);
}

TEST_CASE("subtitle sidecar: formatting, color, and ASS placement directives are preserved") {
    const std::string srt =
        "1\n"
        "00:00:01,000 --> 00:00:03,000\n"
        "{\\an8}<B>Bold</B> <I>Italic</I> <s>Strike</s> <font color=\"#FFFF00\">Yellow</font> "
        "<font color=cyan>Cyan</font>\n";
    player::SubtitleSidecar sidecar;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    REQUIRE(player::parseSrt(srt, "fmt.srt", sidecar, error, detail));
    REQUIRE(sidecar.cues.size() == 1);
    const std::string& ass = sidecar.cues[0].ass;
    CHECK(ass.find("{\\an8}") != std::string::npos);
    CHECK(ass.find("{\\b1}Bold{\\b0}") != std::string::npos);
    CHECK(ass.find("{\\i1}Italic{\\i0}") != std::string::npos);
    CHECK(ass.find("{\\s1}Strike{\\s0}") != std::string::npos);
    CHECK(ass.find("{\\c&H00FFFF&}Yellow{\\c}") != std::string::npos);
    CHECK(ass.find("{\\c&HFFFF00&}Cyan{\\c}") != std::string::npos);
}
