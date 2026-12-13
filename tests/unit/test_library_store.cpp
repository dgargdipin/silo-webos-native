#include <doctest.h>

#include <filesystem>
#include <unistd.h>
#include <fstream>

#include "media/library_store.hpp"

namespace {

struct TempPath {
    std::filesystem::path path;
    TempPath() {
        path = std::filesystem::temp_directory_path() /
               ("silo-library-" + std::to_string(::getpid()) + ".json");
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempPath() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

} // namespace

TEST_CASE("m3 library store round-trips and handles absence/corruption") {
    TempPath tmp;
    media::LibraryStore store;
    std::string error;
    REQUIRE(store.load(tmp.path.string(), error)); // absent = empty, not an error
    CHECK(store.size() == 0);
    store.recordProgress("movie-1", "Movie", "http://host/a.mkv", 5000000000LL, 10000000000LL, 1000);
    REQUIRE(store.save(tmp.path.string(), error));

    media::LibraryStore loaded;
    REQUIRE(loaded.load(tmp.path.string(), error));
    REQUIRE(loaded.find("movie-1") != nullptr);
    CHECK(loaded.find("movie-1")->positionNs == 5000000000LL);
    CHECK(loaded.find("movie-1")->sourceUri == "http://host/a.mkv");

    std::ofstream(tmp.path) << "{ this is not json";
    media::LibraryStore corrupt;
    CHECK_FALSE(corrupt.load(tmp.path.string(), error));
    CHECK(corrupt.size() == 0);
    CHECK(error.find("corrupt") != std::string::npos);
}

TEST_CASE("m3 library progress is clamped and watched items retire") {
    media::LibraryStore store;
    store.recordProgress("a", "A", "u1", -5, 1000, 1);
    CHECK(store.find("a")->positionNs == 0); // never a negative resume point
    store.recordProgress("a", "A", "u1", 5000, 1000, 2);
    CHECK(store.find("a")->positionNs == 1000); // clamped to duration
    store.recordProgress("b", "B", "u2", 10, 100, 3);
    store.markWatched("b", 4);
    CHECK(store.find("b")->watched);
    CHECK(store.recent(10).size() == 1); // watched retires Continue Watching
    CHECK(store.recent(10)[0].id == "a");
    // New progress below the end re-opens a watched item.
    store.recordProgress("b", "B", "u2", 50, 100, 5);
    CHECK_FALSE(store.find("b")->watched);
    CHECK(store.recent(10)[0].id == "b"); // newest first
    CHECK(store.recent(1).size() == 1);   // limit honored
}
