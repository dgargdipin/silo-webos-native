#include <doctest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "media/media_source.hpp"

namespace {

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(const char* name = "silo-media-test.bin") {
        path = std::filesystem::temp_directory_path() / name;
        std::ofstream(path) << "media";
    }
    ~TempFile() { std::error_code ec; std::filesystem::remove(path, ec); }
};

media::MediaSource localVersion(const std::string& versionId, const std::filesystem::path& path) {
    media::MediaSource source;
    source.uri = path.string();
    source.versionId = versionId;
    source.type = media::SourceType::LocalFile;
    source.available = true;
    return source;
}

std::int64_t systemNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

TEST_CASE("m3 source classification is explicit") {
    using media::SourceResolver;
    using media::SourceType;
    CHECK(SourceResolver::classify("/movies/a.mkv") == SourceType::LocalFile);
    CHECK(SourceResolver::classify("file:///movies/a.mkv") == SourceType::LocalFile);
    CHECK(SourceResolver::classify("http://host/a.mkv") == SourceType::Http);
    CHECK(SourceResolver::classify("https://host/a.mkv") == SourceType::Http);
    CHECK(SourceResolver::classify("ether://server/item") == SourceType::Ether);
    CHECK(SourceResolver::classify("smb://nas/share/a.mkv") == SourceType::Ether); // unsupported, not fake-local
    CHECK(SourceResolver::classify("") == SourceType::LocalFile); // empty is an invalid bare path, probed later
    // Schemes are matched case-insensitively.
    CHECK(SourceResolver::classify("HTTP://host/a.mkv") == SourceType::Http);
    CHECK(SourceResolver::classify("Https://host/a.mkv") == SourceType::Http);
    CHECK(SourceResolver::classify("FILE:///movies/a.mkv") == SourceType::LocalFile);
    CHECK(SourceResolver::classify("ETHER://server/item") == SourceType::Ether);
    // Unknown schemes are rejected, never guessed as a local path.
    CHECK(SourceResolver::classify("gopher://host/a.mkv") == SourceType::Unknown);
    CHECK(SourceResolver::classify("://host/a.mkv") == SourceType::Unknown);
    CHECK(SourceResolver::supported(SourceType::LocalFile));
    CHECK(SourceResolver::supported(SourceType::Http));
    CHECK_FALSE(SourceResolver::supported(SourceType::Ether)); // optional client, not in this slice
    CHECK_FALSE(SourceResolver::supported(SourceType::Unknown));
    CHECK(std::string(SourceResolver::typeName(SourceType::Unknown)) == "unknown");
}

TEST_CASE("m3 local probe checks existence and readability") {
    TempFile tmp;
    using media::SourceResolver;
    const auto ok = SourceResolver::probe(tmp.path.string());
    CHECK(ok.type == media::SourceType::LocalFile);
    CHECK(ok.available);
    const auto missing = SourceResolver::probe((tmp.path.parent_path() / "nope-does-not-exist.mkv").string());
    CHECK_FALSE(missing.available);
    CHECK(missing.resourceIdentity.empty());
    // A case-insensitive file:// spelling probes the same file. The scheme is
    // normalised to lower case (RFC 3986 3.1) because some transports reject
    // the upper-case spelling; the rest of the URI is untouched.
    const std::string fileUri = "FILE://" + tmp.path.string();
    const auto viaUri = SourceResolver::probe(fileUri);
    CHECK(viaUri.type == media::SourceType::LocalFile);
    CHECK(viaUri.available);
    CHECK(viaUri.uri == "file://" + tmp.path.string());
    CHECK(viaUri.resourceIdentity == ok.resourceIdentity);
    // HTTP is attempted (availability is not a network claim and its identity
    // is unknown until an open observes it).
    const auto http = SourceResolver::probe("http://192.168.1.5:8766/a.mkv");
    CHECK(http.type == media::SourceType::Http);
    CHECK(http.available);
    CHECK(http.resourceIdentity.empty());
    CHECK_FALSE(SourceResolver::probe("http:///a.mkv").available);
}

TEST_CASE("m3 local identity is canonical path, size and mtime") {
    TempFile tmp("silo-identity.mkv");
    const auto before = media::SourceResolver::probe(tmp.path.string());
    REQUIRE(before.available);
    const std::string canonical = std::filesystem::weakly_canonical(tmp.path).string();
    const std::string size = std::to_string(std::filesystem::file_size(tmp.path));
    CHECK(before.resourceIdentity.find(canonical + "|" + size + "|") != std::string::npos);

    // mtime is part of identity even when the bytes did not change.
    std::filesystem::last_write_time(
        tmp.path, std::filesystem::last_write_time(tmp.path) + std::chrono::hours(1));
    const auto afterMtime = media::SourceResolver::probe(tmp.path.string());
    CHECK(afterMtime.resourceIdentity != before.resourceIdentity);

    // So is size.
    { std::ofstream(tmp.path) << "media-longer"; }
    const auto afterSize = media::SourceResolver::probe(tmp.path.string());
    CHECK(afterSize.resourceIdentity != afterMtime.resourceIdentity);
}

TEST_CASE("m3 exact version resolution keeps cuts and progress separate") {
    TempFile theatrical("silo-cut-theatrical.mkv");
    TempFile directors("silo-cut-directors.mkv");
    media::MediaItem movie;
    movie.id = "movie-42";
    movie.title = "Movie"; // one title, two cuts
    movie.sources.push_back(localVersion("theatrical", theatrical.path));
    movie.sources.push_back(localVersion("directors", directors.path));

    std::string error;
    const auto first = media::SourceResolver::resolveExact(movie, "theatrical", error);
    REQUIRE(first.has_value());
    CHECK(error.empty());
    CHECK(first->itemId == "movie-42");
    CHECK(first->versionId == "theatrical");
    CHECK(first->source.uri == theatrical.path.string());

    const auto second = media::SourceResolver::resolveExact(movie, "directors", error);
    REQUIRE(second.has_value());
    CHECK(second->versionId == "directors");
    CHECK(second->source.uri == directors.path.string());
    CHECK(first->source.resourceIdentity != second->source.resourceIdentity);

    // Progress is keyed by stable identity, so the cuts never collide even
    // though they share one title and duration.
    std::map<std::string, std::int64_t> progress;
    progress[first->itemId + "|" + first->versionId] = 5000;
    progress[second->itemId + "|" + second->versionId] = 9000;
    CHECK(progress.size() == 2);
    CHECK(progress["movie-42|theatrical"] == 5000);
    CHECK(progress["movie-42|directors"] == 9000);
}

TEST_CASE("m3 exact version resolution never substitutes another cut") {
    TempFile available("silo-available.mkv");
    media::MediaItem movie;
    movie.id = "movie-7";
    movie.sources.push_back(localVersion("4k", available.path));
    media::MediaSource gone;
    gone.uri = (available.path.parent_path() / "silo-unavailable-1080p.mkv").string();
    gone.versionId = "1080p";
    movie.sources.push_back(gone);

    std::string error;
    CHECK_FALSE(media::SourceResolver::resolveExact(movie, "1080p", error).has_value());
    CHECK(error.find("1080p") != std::string::npos);
    CHECK(error.find("not available") != std::string::npos);
    CHECK(error.find(gone.uri) != std::string::npos);              // reports what was asked for
    CHECK(error.find(available.path.string()) == std::string::npos); // never the other cut

    // A missing, unspecified or duplicated exact identity is an explicit
    // failure, never a pick.
    CHECK_FALSE(media::SourceResolver::resolveExact(movie, "extended", error).has_value());
    CHECK(error.find("not found") != std::string::npos);
    CHECK_FALSE(media::SourceResolver::resolveExact(movie, "", error).has_value());
    CHECK(error.find("no version requested") != std::string::npos);
    movie.sources.push_back(localVersion("4k", available.path));
    CHECK_FALSE(media::SourceResolver::resolveExact(movie, "4k", error).has_value());
    CHECK(error.find("duplicate") != std::string::npos);
}

TEST_CASE("m3 expired resource fails instead of being replaced") {
    media::MediaItem remote;
    remote.id = "movie-9";
    media::MediaSource signedOriginal;
    signedOriginal.uri = "https://alice:hunter2@cdn.example/a.mkv?token=s3cr3t&expires=1";
    signedOriginal.versionId = "original";
    signedOriginal.expiresAtNs = 1; // 1970: long expired
    remote.sources.push_back(signedOriginal);
    media::MediaSource remux;
    remux.uri = "http://cdn.example/a-remux.mkv";
    remux.versionId = "remux";
    remote.sources.push_back(remux);

    std::string error;
    CHECK_FALSE(media::SourceResolver::resolveExact(remote, "original", error).has_value());
    CHECK(error.find("expired") != std::string::npos);
    CHECK(error.find("original") != std::string::npos);
    CHECK(error.find("remux") == std::string::npos); // no substitution, not even in the reason
    // Redaction still holds for userinfo and query values.
    CHECK(error.find("alice") == std::string::npos);
    CHECK(error.find("hunter2") == std::string::npos);
    CHECK(error.find("s3cr3t") == std::string::npos);
    CHECK(error.find("cdn.example/a.mkv") != std::string::npos);
    CHECK(error.find("token=***") != std::string::npos);

    // The same version identity with a renewed delivery URI resolves; the URI
    // is neither rewritten nor dereferenced by the resolver.
    remote.sources[0].uri = "https://cdn.example/a.mkv?token=fresh";
    remote.sources[0].expiresAtNs = systemNowNs() + 3600LL * 1000000000LL;
    const auto renewed = media::SourceResolver::resolveExact(remote, "original", error);
    REQUIRE(renewed.has_value());
    CHECK(error.empty());
    CHECK(renewed->versionId == "original");
    CHECK(renewed->source.uri == remote.sources[0].uri);
    CHECK(renewed->source.resourceIdentity.empty()); // unopened network identity is unknown
}

TEST_CASE("m3 unsupported schemes are rejected, not resolved") {
    media::MediaItem item;
    item.id = "item-1";
    media::MediaSource unknown;
    unknown.uri = "gopher://host/a.mkv";
    unknown.versionId = "v1";
    item.sources.push_back(unknown);
    media::MediaSource ether;
    ether.uri = "ether://server/item";
    ether.versionId = "v2";
    item.sources.push_back(ether);

    std::string error;
    CHECK_FALSE(media::SourceResolver::resolveExact(item, "v1", error).has_value());
    CHECK(error.find("unsupported") != std::string::npos);
    CHECK(error.find("unknown") != std::string::npos);
    CHECK(error.find("gopher://host/a.mkv") != std::string::npos);
    CHECK_FALSE(media::SourceResolver::resolveExact(item, "v2", error).has_value());
    CHECK(error.find("unsupported") != std::string::npos);
    CHECK(error.find("ether") != std::string::npos);
}

TEST_CASE("m3 the display title comes from the filename parameter and never the token") {
    // The signed link a CDN serves. The viewer label is the allowlisted name,
    // not the transport value, and the token is never read.
    CHECK(media::displayTitle(
              "https://cdn.example/movies/abc123?token=s3cr3t&filename=Rocky%20Balboa.mkv") ==
          "Rocky Balboa.mkv");
    // Every allowlisted parameter names the file; the first one present wins.
    CHECK(media::displayTitle("https://cdn.example/x?file=First&filename=Second") == "First");
    CHECK(media::displayTitle("https://cdn.example/x?name=By%20Name") == "By Name");
    CHECK(media::displayTitle("https://cdn.example/x?title=By%20Title") == "By Title");
    // A non-allowlisted parameter is never a label, whatever it carries: the
    // path basename is what remains safe.
    CHECK(media::displayTitle("https://cdn.example/x?token=Rocky.mkv") == "x");
    // No safe parameter: the path basename is the label.
    CHECK(media::displayTitle("https://cdn.example/a/b/Rocky.mkv?token=s3cr3t") == "Rocky.mkv");
    CHECK(media::displayTitle("/media/usb/Rocky.mkv") == "Rocky.mkv");
    // Query syntax and control characters never reach the label, and an
    // all-mask (already redacted) value is not a label either.
    CHECK(media::displayTitle("https://cdn.example/x?filename=a%26b%3Dc") == "a b c");
    CHECK(media::displayTitle("https://cdn.example/x?filename=bad%0Aname") == "bad name");
    CHECK(media::displayTitle("https://cdn.example/x?filename=***") == "x");
    CHECK(media::displayTitle("https://cdn.example/x?filename=") == "x");
    // Bounded: the label never grows to a path-length string.
    CHECK(media::displayTitle("https://cdn.example/x?filename=" + std::string(400, 'a')).size() ==
          120);
    // A URL with no path has no basename: the redacted URI is the fallback.
    CHECK(media::displayTitle("https://cdn.example?token=s3cr3t") ==
          "https://cdn.example?token=***");
}

TEST_CASE("a title derived from a nested locator shows no query or fragment") {
    CHECK(media::displayTitle(
              "https://proxy.test/play?file=%2Fmovies%2FDune.mkv%3Fsig%3DMARKER&sig=OUTER") ==
          "Dune.mkv");
    CHECK(media::displayTitle("https://proxy.test/play?filename=Dune.mkv%23fragment") ==
          "Dune.mkv");
    CHECK(media::displayTitle("https://proxy.test/play?file=Dune.mkv%3Fother%3Dhidden") ==
          "Dune.mkv");
    CHECK(media::displayTitle(
              "https://proxy.test/play?file=Dune.mkv%3Fnext%3Dhttps%3A%2F%2Fstorage.test") ==
          "Dune.mkv");
    CHECK(media::displayTitle(
              "https://proxy.test/play?file=https%3A%2F%2Fuser%3Asecret%40storage.test") ==
          "play");
    CHECK(media::displayTitle("https://proxy.test/play?title=Film%20%2F%20Original") ==
          "Film / Original");
}
