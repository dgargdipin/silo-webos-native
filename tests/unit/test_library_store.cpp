#include <doctest.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "media/library_store.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("silo-library-" + std::to_string(::getpid()) + "-" + std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
        std::filesystem::remove_all(path, ec);
    }
    std::string file(const std::string& name = "library.json") const { return (path / name).string(); }
};

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeFile(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::size_t fileCount(const std::filesystem::path& dir) {
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++count;
    }
    return count;
}

} // namespace

TEST_CASE("m3 library store round-trips through a temp directory") {
    TempDir tmp;
    media::LibraryStore store;
    std::string error;
    REQUIRE(store.load(tmp.file(), error)); // absent = empty, not an error
    CHECK(store.status() == media::StoreStatus::Absent);
    CHECK_FALSE(store.needsReset());
    CHECK(store.size() == 0);

    store.recordProgress("movie-1", "Movie", "http://host/a.mkv",
                         media::IdentityStrength::Verified, 5000000000LL, 10000000000LL, 1000);
    REQUIRE(store.save(tmp.file(), error));
    CHECK(store.status() == media::StoreStatus::Ok);
    CHECK(readFile(tmp.file()).find("\"version\": 1") != std::string::npos);
    CHECK(fileCount(tmp.path) == 1); // no temp file left behind

    media::LibraryStore loaded;
    REQUIRE(loaded.load(tmp.file(), error));
    REQUIRE(loaded.find("movie-1") != nullptr);
    CHECK(loaded.find("movie-1")->positionNs == 5000000000LL);
    CHECK(loaded.find("movie-1")->durationNs == 10000000000LL);
    CHECK(loaded.find("movie-1")->sourceUri == "http://host/a.mkv");
    CHECK(loaded.checkpoint("movie-1") == media::Checkpoint{5000000000LL, 10000000000LL});
    CHECK_FALSE(loaded.checkpoint("unknown").has_value());
}

TEST_CASE("m3 library store reports corruption and never overwrites it") {
    TempDir tmp;
    writeFile(tmp.file(), "{ this is not json");
    media::LibraryStore store;
    std::string error;
    CHECK_FALSE(store.load(tmp.file(), error));
    CHECK(store.status() == media::StoreStatus::Corrupt);
    CHECK(store.needsReset());
    CHECK(store.size() == 0);
    CHECK(error.find("corrupt") != std::string::npos);

    store.recordProgress("a", "A", "u", media::IdentityStrength::Verified, 10, 100, 1);
    CHECK_FALSE(store.save(tmp.file(), error)); // refused: the old bytes still matter
    CHECK(error.find("reset") != std::string::npos);
    CHECK(readFile(tmp.file()) == "{ this is not json");

    store.reset();
    store.recordProgress("a", "A", "u", media::IdentityStrength::Verified, 10, 100, 2);
    REQUIRE(store.save(tmp.file(), error));
    CHECK(store.size() == 1);
}

TEST_CASE("m3 an impossible saved position is repaired, never fatal") {
    TempDir tmp;
    // An earlier build could persist a replay's position beyond the completed
    // viewing's duration. That must not make the whole library unreadable.
    writeFile(tmp.file(),
              R"({"version": 1, "entries": [)"
              R"({"id": "a", "positionNs": 61000000000, "durationNs": 60000000000},)"
              R"({"id": "b", "positionNs": 5000000000, "durationNs": 60000000000}]})");
    media::LibraryStore store;
    std::string error;
    CHECK(store.load(tmp.file(), error));
    CHECK(store.status() == media::StoreStatus::Repaired);
    REQUIRE(store.size() == 2);
    CHECK(store.find("a")->positionNs == 61000000000);
    CHECK(store.find("a")->durationNs == 0);        // stale bound dropped
    CHECK(store.find("a")->repaired);
    CHECK_FALSE(store.find("b")->repaired);         // the healthy entry is untouched
    CHECK(store.find("b")->durationNs == 60000000000);
    // Saving rewrites a valid document; loading it again needs no repair.
    REQUIRE(store.save(tmp.file(), error));
    media::LibraryStore again;
    CHECK(again.load(tmp.file(), error));
    CHECK(again.status() == media::StoreStatus::Ok);
    CHECK(again.size() == 2);
}

TEST_CASE("m3 library store rejects schema-invalid documents") {
    TempDir tmp;
    const std::string badDocs[] = {
        R"({"entries": []})",                                              // no version
        R"({"version": 2, "entries": []})",                                // unknown schema
        R"({"version": 1, "entries": {}})",                                // entries not an array
        R"({"version": 1, "entries": [{}]})",                              // entry without id
        R"({"version": 1, "entries": [{"id": "a", "positionNs": -1}]})",    // negative position
        // over-duration is NOT here: it is repaired (bound dropped, position
        // kept) so one impossible record cannot erase every other title.
        R"({"version": 1, "entries": [{"id": "a"}, {"id": "a"}]})",         // duplicate id
    };
    for (const std::string& doc : badDocs) {
        writeFile(tmp.file(), doc);
        media::LibraryStore store;
        std::string error;
        CHECK_FALSE(store.load(tmp.file(), error));
        CHECK(store.status() == media::StoreStatus::UnsupportedSchema);
        CHECK(store.needsReset());
        CHECK(store.size() == 0);
        CHECK(error.find("invalid library document") != std::string::npos);
        // Still not overwritten.
        CHECK_FALSE(store.save(tmp.file(), error));
        CHECK(readFile(tmp.file()) == doc);
    }
}

TEST_CASE("m3 library store clamping uses the last known duration") {
    media::LibraryStore store;
    // A previously observed duration clamps a later position even when the new
    // duration is unknown (0) and the caller reports beyond the end.
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 500, 1000, 1);
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 9000, 0, 2);
    CHECK(store.find("a")->positionNs == 1000);
    CHECK(store.find("a")->durationNs == 1000);
    // A new entry with no known duration keeps the observed position.
    store.recordProgress("b", "B", "u2", media::IdentityStrength::Verified, 250, 0, 3);
    CHECK(store.find("b")->positionNs == 250);
    CHECK(store.find("b")->durationNs == 0);
    // An unobserved position (-1) never replaces a saved resume point.
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, -1, 0, 4);
    CHECK(store.find("a")->positionNs == 1000);
    // Negative values are rejected outright for a fresh entry.
    store.recordProgress("c", "C", "u3", media::IdentityStrength::Verified, -5, 1000, 5);
    CHECK(store.find("c")->positionNs == 0);
    // A known duration is never exceeded.
    store.recordProgress("c", "C", "u3", media::IdentityStrength::Verified, 5000, 1000, 6);
    CHECK(store.find("c")->positionNs == 1000);
}

TEST_CASE("m3 library store retires watched items on natural completion") {
    media::LibraryStore store;
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 900, 1000, 1);
    store.recordCompletion("a", "A", "u1", 1000, 2); // natural completion
    CHECK(store.find("a")->watched);
    CHECK(store.find("a")->positionNs == 1000);
    CHECK_FALSE(store.checkpoint("a").has_value()); // no resume point for a finished item
    CHECK(store.recent(10).empty());

    store.recordProgress("b", "B", "u2", media::IdentityStrength::Verified, 10, 100, 3);
    CHECK(store.recent(10).size() == 1);
    CHECK(store.recent(10)[0].id == "b");
    // Progress below the end re-opens a retired item.
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 500, 1000, 4);
    CHECK_FALSE(store.find("a")->watched);
    CHECK(store.recent(10)[0].id == "a"); // newest first
    CHECK(store.recent(1).size() == 1);   // limit honored
}

TEST_CASE("m3 library store records a first-play completion without a checkpoint") {
    media::LibraryStore store;
    store.recordCompletion("a", "A", "u1", 1000, 5);
    REQUIRE(store.find("a") != nullptr);
    CHECK(store.find("a")->watched);
    CHECK(store.find("a")->positionNs == 1000);
    CHECK(store.find("a")->durationNs == 1000);
    CHECK_FALSE(store.checkpoint("a").has_value());
    CHECK(store.recent(10).empty());

    // A completion dominates an earlier checkpoint for the same id.
    store.recordProgress("b", "B", "u2", media::IdentityStrength::Verified, 250, 1000, 6);
    store.recordCompletion("b", "B", "u2", 1000, 7);
    CHECK(store.find("b")->watched);
    CHECK(store.find("b")->positionNs == 1000);

    // An unknown duration keeps the one already known.
    store.recordCompletion("b", "B", "u2", 0, 8);
    CHECK(store.find("b")->durationNs == 1000);
    CHECK(store.find("b")->positionNs == 1000);
}

TEST_CASE("m3 library store refuses a document larger than its read limit") {
    TempDir tmp;
    media::LibraryStore store;
    std::string error;
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 10, 100, 1);
    REQUIRE(store.save(tmp.file(), error));
    const std::string before = readFile(tmp.file());

    // A document this large is refused on write instead of being saved and
    // then read back as corrupt.
    media::LibraryStore oversized;
    oversized.recordProgress("b", std::string(4u << 20, 'x'), "u2",
                                  media::IdentityStrength::Verified, 10, 100, 2);
    CHECK_FALSE(oversized.save(tmp.file(), error));
    CHECK(error.find("larger than") != std::string::npos);
    CHECK(readFile(tmp.file()) == before);
    CHECK(fileCount(tmp.path) == 1);
}

TEST_CASE("m3 library store refuses a write that cannot be serialized") {
    TempDir tmp;
    media::LibraryStore store;
    std::string error;
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 10, 100, 1);
    REQUIRE(store.save(tmp.file(), error));
    const std::string before = readFile(tmp.file());

    media::LibraryStore bad;
    // Invalid UTF-8 cannot be serialized: the old file must survive.
    bad.recordProgress("b", std::string("B\xff"), "u2", media::IdentityStrength::Verified, 10,
                       100, 2);
    CHECK_FALSE(bad.save(tmp.file(), error));
    CHECK_FALSE(error.empty());
    CHECK(readFile(tmp.file()) == before);
    CHECK(fileCount(tmp.path) == 1);
}

TEST_CASE("m3 library store failed io leaves the previous file intact") {
    if (::geteuid() == 0) {
        MESSAGE("running as root: directory permissions cannot be enforced, io failure path skipped");
        return;
    }
    TempDir tmp;
    media::LibraryStore store;
    std::string error;
    store.recordProgress("a", "A", "u1", media::IdentityStrength::Verified, 10, 100, 1);
    REQUIRE(store.save(tmp.file(), error));
    const std::string before = readFile(tmp.file());
    std::filesystem::permissions(tmp.path, std::filesystem::perms::owner_read |
                                                std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::replace);
    media::LibraryStore second;
    second.recordProgress("b", "B", "u2", media::IdentityStrength::Verified, 20, 200, 2);
    CHECK_FALSE(second.save(tmp.file(), error));
    CHECK_FALSE(error.empty());
    std::filesystem::permissions(tmp.path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    CHECK(readFile(tmp.file()) == before);
}

TEST_CASE("m3 library store records which evidence an identity is worth") {
    TempDir tmp;
    media::LibraryStore store;
    std::string error;
    // Two records with the same shape, one strong and one weak.
    store.recordProgress("verified-digest", "Film", "u", media::IdentityStrength::Verified, 500, 1000, 1);
    store.recordProgress("length-only", "Film", "u", media::IdentityStrength::Uncertain, 600, 1000, 2);
    REQUIRE(store.save(tmp.file(), error));
    const std::string bytes = readFile(tmp.file());
    CHECK(bytes.find("\"identityStrength\": \"verified\"") != std::string::npos);
    CHECK(bytes.find("\"identityStrength\": \"uncertain\"") != std::string::npos);

    media::LibraryStore loaded;
    REQUIRE(loaded.load(tmp.file(), error));
    REQUIRE(loaded.find("verified-digest") != nullptr);
    CHECK(loaded.find("verified-digest")->identityStrength == media::IdentityStrength::Verified);
    REQUIRE(loaded.find("length-only") != nullptr);
    CHECK(loaded.find("length-only")->identityStrength == media::IdentityStrength::Uncertain);
    // A weak identity is still an offerable resume point: what it may not do is
    // retire one or claim the bytes.
    CHECK(loaded.checkpoint("length-only") == media::Checkpoint{600, 1000});
}

TEST_CASE("m3 library store refuses a record whose strength word it cannot read") {
    TempDir tmp;
    writeFile(tmp.file(),
              R"({"version": 1, "entries": [{"id": "a", "identityStrength": "probably", "positionNs": 1}]})");
    media::LibraryStore store;
    std::string error;
    CHECK_FALSE(store.load(tmp.file(), error));
    CHECK(error.find("identityStrength") != std::string::npos);
    CHECK(store.size() == 0);
}

TEST_CASE("m3 library store treats an older record without a strength as verified") {
    // Every identity an earlier build could write was strong (a verified digest
    // or a local file's stat identity), so absence means verified, not unknown.
    TempDir tmp;
    writeFile(tmp.file(),
              R"({"version": 1, "entries": [{"id": "a", "positionNs": 500, "durationNs": 1000}]})");
    media::LibraryStore store;
    std::string error;
    REQUIRE(store.load(tmp.file(), error));
    REQUIRE(store.find("a") != nullptr);
    CHECK(store.find("a")->identityStrength == media::IdentityStrength::Verified);
}

TEST_CASE("m3 an uncertain resume cannot retire watched state") {
    media::LibraryStore store;
    // A weak sample never marks an item finished, however far it got.
    store.recordProgress("weak", "Film", "u", media::IdentityStrength::Uncertain, 999, 1000, 1);
    REQUIRE(store.find("weak") != nullptr);
    CHECK_FALSE(store.find("weak")->watched);
    CHECK(store.checkpoint("weak") == media::Checkpoint{999, 1000});
    // It does not re-open a finished item either: that claim needs proof, so
    // the state it cannot prove is left exactly as it was.
    store.recordCompletion("done", "Film", "u", 1000, 2);
    REQUIRE(store.find("done") != nullptr);
    REQUIRE(store.find("done")->watched);
    store.recordProgress("done", "Film", "u", media::IdentityStrength::Uncertain, 10, 1000, 3);
    CHECK(store.find("done")->watched);
    CHECK_FALSE(store.checkpoint("done").has_value());
    // A verified sample still does both, so the rule is the strength, not the
    // absence of the behaviour.
    store.recordProgress("done", "Film", "u", media::IdentityStrength::Verified, 10, 1000, 4);
    CHECK_FALSE(store.find("done")->watched);
    CHECK(store.checkpoint("done") == media::Checkpoint{10, 1000});
}

TEST_CASE("m3 media identity is not the uri") {
    TempDir tmp;
    const std::string filePath = tmp.file("movie.mkv");
    writeFile(filePath, "one");
    const std::string first = media::mediaIdentity(filePath);
    CHECK(first.rfind("file:", 0) == 0);
    CHECK(first.find(filePath) != std::string::npos);
    CHECK(first != filePath);
    CHECK(media::mediaIdentity("file://" + filePath) == first);
    // A replaced file is a different version.
    writeFile(filePath, "two versions");
    CHECK(media::mediaIdentity(filePath) != first);
    // A signed network URL is never an identity: the caller's id is.
    const std::string signedUrl = "http://cdn/host/x.mkv?token=secret";
    CHECK(media::mediaIdentity(signedUrl).empty());
    CHECK(media::mediaIdentity(signedUrl, "item-42") == "item-42");
    CHECK(media::mediaIdentity(tmp.file("missing.mkv")).empty()); // unobserved
}
