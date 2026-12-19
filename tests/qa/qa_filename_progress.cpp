#include <doctest.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "media/library_store.hpp"
#include "media/media_source.hpp"
#include "media/sources_model.hpp"

/// Stop a movie whose signed download link carries a Latin-1 filename
/// (Café). A display label that cannot be decoded must not lose progress.
TEST_CASE("QA a legacy encoded filename cannot block saving a checkpoint") {
    char dir[] = "tests/qa/.filename-XXXXXX";
    REQUIRE(::mkdtemp(dir));
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        }
    } scratch{dir};
    const auto path = (scratch.dir / "library.json").string();
    const std::string uri = "https://cdn.test/download?filename=Caf%E9.mkv&sig=QA_ONLY";
    media::SourcesModel sources;
    std::string error;
    REQUIRE_MESSAGE(sources.add(uri, error), error);
    const auto& link = sources.sources().front();
    REQUIRE(link.uri == uri);
    media::LibraryStore library;
    constexpr int64_t minute = 60'000'000'000;
    library.recordProgress("first", "First film", "https://cdn.test/first.mkv",
                           media::IdentityStrength::Verified, minute, 90 * minute, 1);
    REQUIRE_MESSAGE(library.save(path, error), error);
    library.recordProgress("second", media::displayTitle(link.uri), media::redactUri(link.uri),
                           media::IdentityStrength::Verified, 15 * minute, 100 * minute, 2,
                           link.sourceId);
    const bool saved = library.save(path, error);
    CAPTURE(error);
    CHECK(saved);
    media::LibraryStore restored;
    std::string reloadError;
    REQUIRE_MESSAGE(restored.load(path, reloadError), reloadError);
    REQUIRE(restored.checkpoint("first"));
    CAPTURE(restored.entries().size());
    const auto checkpoint = restored.checkpoint("second");
    REQUIRE(checkpoint.has_value());
    CHECK(checkpoint->positionNs == 15 * minute);
}
