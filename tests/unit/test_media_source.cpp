#include <doctest.h>

#include <filesystem>
#include <fstream>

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
    CHECK(SourceResolver::supported(SourceType::LocalFile));
    CHECK(SourceResolver::supported(SourceType::Http));
    CHECK_FALSE(SourceResolver::supported(SourceType::Ether)); // optional client, not in this slice
}

TEST_CASE("m3 local probe checks existence and readability") {
    TempFile tmp;
    using media::SourceResolver;
    const auto ok = SourceResolver::probe(tmp.path.string());
    CHECK(ok.type == media::SourceType::LocalFile);
    CHECK(ok.available);
    const auto missing = SourceResolver::probe((tmp.path.parent_path() / "nope-does-not-exist.mkv").string());
    CHECK_FALSE(missing.available);
    // HTTP is attempted (availability is not a network claim).
    const auto http = SourceResolver::probe("http://192.168.1.5:8766/a.mkv");
    CHECK(http.type == media::SourceType::Http);
    CHECK(http.available);
    CHECK_FALSE(SourceResolver::probe("http:///a.mkv").available);
}

TEST_CASE("m3 resolver picks the first available supported source") {
    TempFile tmp;
    media::MediaItem item;
    item.id = "movie-1";
    item.title = "Movie";
    // Unsupported/unavailable entries are skipped in order.
    item.sources.push_back({"smb://nas/a.mkv", media::SourceType::Ether, true});
    item.sources.push_back({(tmp.path.parent_path() / "missing.mkv").string(),
                            media::SourceType::LocalFile, false});
    item.sources.push_back({tmp.path.string(), media::SourceType::LocalFile, true});
    item.sources.push_back({"http://host/a.mkv", media::SourceType::Http, true});
    const auto resolved = media::SourceResolver::resolve(item);
    REQUIRE(resolved.has_value());
    CHECK(resolved->uri == tmp.path.string());
    // Nothing usable -> nullopt, never a guessed source.
    item.sources.clear();
    CHECK_FALSE(media::SourceResolver::resolve(item).has_value());
}
