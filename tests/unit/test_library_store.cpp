#include <doctest.h>

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

#include "media/library_store.hpp"
#include "media/state_directory.hpp"
#include "media/state_worker.hpp"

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

media::TrackPreference preference(media::TrackKind kind, media::TrackPreference base = {}) {
    media::TrackPreference out = std::move(base);
    out.kind = kind;
    out.mediaId = "ether:item-1:rel-1";
    out.sourceId = "src-link-a";
    out.identityStrength = media::IdentityStrength::Verified;
    out.language = "eng";
    out.codec = "ac3";
    out.channelLayout = "5.1";
    out.titleHint = "English 5.1";
    out.selectionRevision = 7;
    return out;
}

std::optional<media::StateResult> waitResult(media::StateWorker& worker) {
    for (int attempt = 0; attempt < 5000; ++attempt) {
        if (auto result = worker.poll()) return result;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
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

TEST_CASE("m3 library store round-trips proven track preferences per profile and edition") {
    TempDir tmp;
    media::LibraryStore store;
    std::string error;

    media::TrackPreference audioPref = preference(media::TrackKind::Audio);
    audioPref.profileScope = "profile-7";
    audioPref.stableTrackId = "track-42";
    REQUIRE(store.recordPreference(audioPref));

    media::TrackPreference subtitlePref = preference(media::TrackKind::Subtitle);
    subtitlePref.profileScope = "profile-7";
    subtitlePref.stableTrackId = "sub-9";
    subtitlePref.language = "fra";
    subtitlePref.codec = "ass";
    subtitlePref.channelLayout.clear();
    subtitlePref.titleHint.clear();
    subtitlePref.selectionRevision = 8;
    REQUIRE(store.recordPreference(subtitlePref));

    // Explicit Off is its own saved choice for an edition, not a missing row.
    media::TrackPreference offPref = audioPref;
    offPref.kind = media::TrackKind::Subtitle;
    offPref.mediaId = "ether:item-2:rel-1";
    offPref.stableTrackId.clear();
    offPref.language.clear();
    offPref.codec.clear();
    offPref.channelLayout.clear();
    offPref.titleHint.clear();
    offPref.explicitOff = true;
    offPref.selectionRevision = 2;
    REQUIRE(store.recordPreference(offPref));

    // A new proven choice for the same key replaces, never duplicates.
    media::TrackPreference updated = audioPref;
    updated.language = "deu";
    updated.selectionRevision = 9;
    REQUIRE(store.recordPreference(updated));
    REQUIRE(store.preferences().size() == 3);

    REQUIRE(store.save(tmp.file(), error));
    const std::string preferencesPath = tmp.file("preferences.json");
    REQUIRE(store.savePreferences(preferencesPath, error));
    const std::string libraryBytes = readFile(tmp.file());
    CHECK(libraryBytes.find("preferences") == std::string::npos);
    CHECK(libraryBytes.find("profileScope") == std::string::npos);
    const std::string bytes = readFile(preferencesPath);
    CHECK(bytes.find("\"profileScope\": \"profile-7\"") != std::string::npos);
    CHECK(bytes.find("\"explicitOff\": true") != std::string::npos);

    media::LibraryStore loaded;
    REQUIRE(loaded.load(tmp.file(), error));
    REQUIRE(loaded.loadPreferences(preferencesPath, error));
    REQUIRE(loaded.preferences().size() == 3);
    const media::TrackPreference* audio = loaded.findPreference(
        audioPref.mediaId, audioPref.sourceId, media::TrackKind::Audio, "profile-7");
    REQUIRE(audio != nullptr);
    CHECK(audio->identityStrength == media::IdentityStrength::Verified);
    CHECK(audio->stableTrackId == "track-42");
    CHECK(audio->language == "deu");
    CHECK(audio->codec == "ac3");
    CHECK(audio->channelLayout == "5.1");
    CHECK(audio->titleHint == "English 5.1");
    CHECK_FALSE(audio->explicitOff);
    CHECK(audio->selectionRevision == 9);

    // The key includes the profile scope, source id, edition and kind.
    CHECK(loaded.findPreference(audioPref.mediaId, audioPref.sourceId,
                                media::TrackKind::Audio, "other-profile") == nullptr);
    CHECK(loaded.findPreference(audioPref.mediaId, "src-other", media::TrackKind::Audio,
                                "profile-7") == nullptr);
    CHECK(loaded.findPreference("ether:item-9:rel-1", audioPref.sourceId,
                                media::TrackKind::Audio, "profile-7") == nullptr);
    CHECK(loaded.findPreference(audioPref.mediaId, audioPref.sourceId,
                                media::TrackKind::Subtitle, "profile-7") != nullptr);

    const media::TrackPreference* off = loaded.findPreference(
        offPref.mediaId, offPref.sourceId, media::TrackKind::Subtitle, "profile-7");
    REQUIRE(off != nullptr);
    CHECK(off->explicitOff);
    CHECK(off->stableTrackId.empty());
    CHECK(off->codec.empty());
    // Explicit Off belongs to one edition: another edition has no preference.
    CHECK(loaded.findPreference(offPref.mediaId, offPref.sourceId, media::TrackKind::Audio,
                                "profile-7") == nullptr);

    // Records that do not identify an edition or a track are refused.
    media::TrackPreference bad = audioPref;
    bad.profileScope.clear();
    CHECK_FALSE(loaded.recordPreference(bad));
    bad = audioPref;
    bad.identityStrength = media::IdentityStrength::Unknown;
    CHECK_FALSE(loaded.recordPreference(bad));
    bad = audioPref;
    bad.sourceId.clear();
    CHECK_FALSE(loaded.recordPreference(bad));
    bad = audioPref;
    bad.explicitOff = true; // Off is only a subtitle choice
    CHECK_FALSE(loaded.recordPreference(bad));
    bad = audioPref;
    bad.stableTrackId.clear();
    bad.language.clear();
    bad.codec.clear();
    CHECK_FALSE(loaded.recordPreference(bad));
    CHECK(loaded.preferences().size() == 3);
}

TEST_CASE("m3 preferences sidecar rejects schema-invalid documents without touching the library") {
    TempDir tmp;
    const std::string preferencesPath = tmp.file("preferences.json");
    const std::string libraryPath = tmp.file();
    writeFile(libraryPath, R"({"version": 1, "entries": [{"id": "keep", "positionNs": 5, "durationNs": 10, "updatedAtMs": 1}]})");
    const std::string badSidecars[] = {
        R"({"version": 1, "preferences": {}})",
        R"({"version": 1, "preferences": [{"profileScope": "local-only", "mediaId": "m", "sourceId": "s", "identityStrength": "verified", "kind": "video", "codec": "aac"}]})",
        R"({"version": 1, "preferences": [{"profileScope": "local-only", "mediaId": "m", "sourceId": "s", "identityStrength": "unknown", "kind": "audio", "codec": "aac"}]})",
        R"({"version": 1, "preferences": [{"profileScope": "local-only", "mediaId": "m", "identityStrength": "verified", "kind": "audio", "codec": "aac"}]})",
        R"({"version": 1, "preferences": [{"profileScope": "local-only", "mediaId": "m", "sourceId": "s", "identityStrength": "verified", "kind": "audio", "codec": "aac", "explicitOff": true}]})",
        R"({"version": 1, "preferences": [{"profileScope": "local-only", "mediaId": "m", "sourceId": "s", "identityStrength": "verified", "kind": "audio"}]})",
        R"({"version": 1, "preferences": [)"
        R"({"profileScope": "local-only", "mediaId": "m", "sourceId": "s", "identityStrength": "verified", "kind": "audio", "codec": "aac"},)"
        R"({"profileScope": "local-only", "mediaId": "m", "sourceId": "s", "identityStrength": "verified", "kind": "audio", "codec": "ac3"}]})",
        R"({"version": 2, "preferences": []})",
    };
    for (const std::string& doc : badSidecars) {
        writeFile(preferencesPath, doc);
        media::LibraryStore store;
        std::string error;
        REQUIRE(store.load(libraryPath, error));
        REQUIRE(store.find("keep") != nullptr);
        CHECK_FALSE(store.loadPreferences(preferencesPath, error));
        CHECK(store.preferencesStatus() == media::StoreStatus::UnsupportedSchema);
        CHECK(store.preferencesNeedReset());
        CHECK(store.preferences().empty());
        CHECK(error.find("invalid preferences document") != std::string::npos);
        CHECK_FALSE(store.savePreferences(preferencesPath, error));
        CHECK(error.find("reset") != std::string::npos);
        // Healthy links/progress still save and load independently.
        REQUIRE(store.save(libraryPath, error));
        CHECK(readFile(preferencesPath) == doc); // never overwritten unreadably
    }
    // Corrupt JSON is also isolated; resetPreferences() is the explicit recovery.
    writeFile(preferencesPath, "{ not json");
    media::LibraryStore store;
    std::string error;
    REQUIRE(store.load(libraryPath, error));
    CHECK_FALSE(store.loadPreferences(preferencesPath, error));
    CHECK(store.preferencesStatus() == media::StoreStatus::Corrupt);
    store.resetPreferences();
    REQUIRE(store.recordPreference(preference(media::TrackKind::Audio)));
    REQUIRE(store.savePreferences(preferencesPath, error));
}

TEST_CASE("m3 corrupt embedded legacy preferences never block healthy links and progress") {
    TempDir tmp;
    writeFile(
        tmp.file(),
        R"({"version": 1, "entries": [{"id": "keep", "positionNs": 5, "durationNs": 10, "updatedAtMs": 1}], "preferences": {}})");
    media::LibraryStore store;
    std::string error;
    REQUIRE(store.load(tmp.file(), error));
    REQUIRE(store.find("keep") != nullptr);
    CHECK(store.size() == 1);
    CHECK(store.preferences().empty());
    CHECK(store.status() == media::StoreStatus::Ok);
}

TEST_CASE("m3 state worker migrates embedded preferences to the sidecar and keeps old-build progress edits") {
    TempDir tmp;
    const media::StateDirectory dir =
        media::resolveStateDirectoryUnderRoot((tmp.path / "state").string());
    REQUIRE(dir.durable);
    const std::string libraryPath = dir.path + "/" + media::StateWorker::kLibraryFile;
    const std::string preferencesPath = dir.path + "/" + media::StateWorker::kPreferencesFile;
    media::TrackPreference audioPref = preference(media::TrackKind::Audio);
    audioPref.profileScope = "profile-7";
    audioPref.stableTrackId = "track-42";
    std::string error;

    // A pre-sidecar library with embedded preferences and progress, exactly as
    // the earlier build wrote it.
    writeFile(libraryPath,
              R"({"version": 1, "entries": [{"id": "movie-1", "title": "Movie", "sourceUri": "http://host/a.mkv", "sourceId": "", "identityStrength": "verified", "positionNs": 5000000000, "durationNs": 10000000000, "watched": false, "updatedAtMs": 1000}], "preferences": [{"profileScope": "profile-7", "mediaId": "ether:item-1:rel-1", "sourceId": "src-link-a", "identityStrength": "verified", "kind": "audio", "stableTrackId": "track-42", "language": "eng", "codec": "ac3", "channelLayout": "5.1", "titleHint": "English 5.1", "explicitOff": false, "selectionRevision": 7}]})");
    CHECK(readFile(libraryPath).find("\"preferences\"") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(preferencesPath));

    {
        media::StateWorker worker(dir);
        worker.load();
        const auto loaded = waitResult(worker);
        REQUIRE(loaded.has_value());
        CHECK(loaded->outcome == media::StateOutcome::Applied);
        REQUIRE(loaded->library != nullptr);
        CHECK(loaded->library->find("movie-1") != nullptr);
        const media::TrackPreference* stored = loaded->library->findPreference(
            audioPref.mediaId, audioPref.sourceId, media::TrackKind::Audio, "profile-7");
        REQUIRE(stored != nullptr);
        CHECK(*stored == audioPref);
    }
    CHECK(std::filesystem::exists(preferencesPath));
    CHECK(readFile(preferencesPath).find("\"profileScope\": \"profile-7\"") != std::string::npos);

    // Downgrade simulation: the old build rewrites library.json with only the
    // keys it knows (dropping embedded preferences) and deletes the progress
    // entry. Upgrading again must not resurrect the deleted entry and must
    // still load the proven preference from the independent sidecar.
    media::LibraryStore oldBuild;
    REQUIRE(oldBuild.load(libraryPath, error));
    REQUIRE(oldBuild.recordPreference(audioPref)); // no-op; overwritten below
    REQUIRE(oldBuild.savePreferences(preferencesPath, error));
    oldBuild.reset();
    oldBuild.recordProgress("other", "Other", "http://host/b.mkv",
                           media::IdentityStrength::Verified, 1, 10, 2000);
    REQUIRE(oldBuild.save(libraryPath, error));
    CHECK(readFile(libraryPath).find("\"preferences\"") == std::string::npos);
    CHECK(readFile(libraryPath).find("movie-1") == std::string::npos);

    {
        media::StateWorker worker(dir);
        worker.load();
        const auto loaded = waitResult(worker);
        REQUIRE(loaded.has_value());
        CHECK(loaded->outcome == media::StateOutcome::Applied);
        REQUIRE(loaded->library != nullptr);
        CHECK(loaded->library->find("movie-1") == nullptr);
        CHECK(loaded->library->find("other") != nullptr);
        const media::TrackPreference* stored = loaded->library->findPreference(
            audioPref.mediaId, audioPref.sourceId, media::TrackKind::Audio, "profile-7");
        REQUIRE(stored != nullptr);
        CHECK(*stored == audioPref);
        // A second load is idempotent: exactly one preference, no duplicate.
        worker.load();
        const auto again = waitResult(worker);
        REQUIRE(again.has_value());
        CHECK(again->outcome == media::StateOutcome::Applied);
        CHECK(again->library->preferences().size() == 1);
    }
}

TEST_CASE("m3 corrupt preferences sidecar blocks only preference writes and never progress") {
    TempDir tmp;
    const media::StateDirectory dir =
        media::resolveStateDirectoryUnderRoot((tmp.path / "state").string());
    REQUIRE(dir.durable);
    const std::string libraryPath = dir.path + "/" + media::StateWorker::kLibraryFile;
    const std::string preferencesPath = dir.path + "/" + media::StateWorker::kPreferencesFile;
    {
        media::StateWorker worker(dir);
        media::ProgressUpdate progress;
        progress.id = "movie-1";
        progress.title = "Movie";
        progress.sourceUri = "http://host/a.mkv";
        progress.identityStrength = media::IdentityStrength::Verified;
        progress.positionNs = 1000;
        progress.durationNs = 5000;
        progress.revision = 1;
        worker.checkpoint(progress);
        const auto result = waitResult(worker);
        REQUIRE(result.has_value());
        CHECK(result->outcome == media::StateOutcome::Applied);
    }
    writeFile(preferencesPath, "{ not json");

    media::StateWorker worker(dir);
    worker.load();
    const auto loaded = waitResult(worker);
    REQUIRE(loaded.has_value());
    CHECK(loaded->outcome == media::StateOutcome::Failed);
    REQUIRE(loaded->library != nullptr);
    CHECK(loaded->library->find("movie-1") != nullptr); // progress still readable

    media::ProgressUpdate next;
    next.id = "movie-1";
    next.title = "Movie";
    next.sourceUri = "http://host/a.mkv";
    next.identityStrength = media::IdentityStrength::Verified;
    next.positionNs = 2000;
    next.durationNs = 5000;
    next.revision = 2;
    worker.checkpoint(next);
    const auto progress = waitResult(worker);
    REQUIRE(progress.has_value());
    CHECK(progress->outcome == media::StateOutcome::Applied); // progress unaffected
    CHECK(progress->library->find("movie-1")->positionNs == 2000);
    CHECK(readFile(libraryPath).find("2000") != std::string::npos);
    CHECK(readFile(preferencesPath) == "{ not json"); // corrupt sidecar preserved

    worker.savePreference(preference(media::TrackKind::Audio));
    const auto rejected = waitResult(worker);
    REQUIRE(rejected.has_value());
    CHECK(rejected->outcome == media::StateOutcome::Rejected);
    CHECK(rejected->error.find("preferences") != std::string::npos);

    worker.reset();
    const auto reset = waitResult(worker);
    REQUIRE(reset.has_value());
    CHECK(reset->outcome == media::StateOutcome::Applied);
    worker.savePreference(preference(media::TrackKind::Audio));
    const auto saved = waitResult(worker);
    REQUIRE(saved.has_value());
    CHECK(saved->outcome == media::StateOutcome::Applied);
    CHECK(saved->library->find("movie-1") != nullptr); // reset kept progress
    CHECK(saved->library->preferences().size() == 1);
}

TEST_CASE("m3 state worker persists track preferences through the library write path") {
    TempDir tmp;
    const media::StateDirectory dir =
        media::resolveStateDirectoryUnderRoot((tmp.path / "state").string());
    REQUIRE(dir.durable);
    const std::string libraryPath = dir.path + "/" + media::StateWorker::kLibraryFile;
    const std::string preferencesPath = dir.path + "/" + media::StateWorker::kPreferencesFile;

    media::TrackPreference audioPref = preference(media::TrackKind::Audio);
    audioPref.profileScope = "profile-7";
    audioPref.stableTrackId = "track-42";
    {
        media::StateWorker worker(dir);
        worker.savePreference(audioPref);
        const auto saved = waitResult(worker);
        REQUIRE(saved.has_value());
        CHECK(saved->outcome == media::StateOutcome::Applied);
        REQUIRE(saved->library != nullptr);
        const media::TrackPreference* stored = saved->library->findPreference(
            audioPref.mediaId, audioPref.sourceId, media::TrackKind::Audio, "profile-7");
        REQUIRE(stored != nullptr);
        CHECK(*stored == audioPref);
    }
    {
        // A fresh worker loads the committed preference before any mutation.
        media::StateWorker worker(dir);
        worker.load();
        const auto loaded = waitResult(worker);
        REQUIRE(loaded.has_value());
        CHECK(loaded->outcome == media::StateOutcome::Applied);
        REQUIRE(loaded->library != nullptr);
        const media::TrackPreference* stored = loaded->library->findPreference(
            audioPref.mediaId, audioPref.sourceId, media::TrackKind::Audio, "profile-7");
        REQUIRE(stored != nullptr);
        CHECK(*stored == audioPref);
        CHECK(readFile(preferencesPath).find("\"profileScope\": \"profile-7\"") !=
              std::string::npos);
        CHECK(readFile(libraryPath).find("\"preferences\"") == std::string::npos);
        CHECK(readFile(libraryPath).find("\"profileScope\"") == std::string::npos);

        media::TrackPreference invalid = audioPref;
        invalid.identityStrength = media::IdentityStrength::Unknown;
        worker.savePreference(invalid);
        const auto rejected = waitResult(worker);
        REQUIRE(rejected.has_value());
        CHECK(rejected->outcome == media::StateOutcome::Rejected);
        CHECK(rejected->error.find("strength") != std::string::npos);
    }
    if (::geteuid() != 0) {
        media::StateWorker worker(dir);
        const std::string before = readFile(preferencesPath);
        const std::string beforeLibrary = readFile(libraryPath);
        std::error_code ec;
        std::filesystem::permissions(dir.path,
                                     std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_exec,
                                     std::filesystem::perm_options::replace, ec);
        media::TrackPreference next = audioPref;
        next.language = "fra";
        next.selectionRevision = 8;
        worker.savePreference(next);
        const auto failed = waitResult(worker);
        REQUIRE(failed.has_value());
        CHECK(failed->outcome == media::StateOutcome::Failed);
        CHECK(failed->status == media::StoreStatus::WriteFailed);
        CHECK(readFile(preferencesPath) == before);
        CHECK(readFile(libraryPath) == beforeLibrary);
        std::filesystem::permissions(dir.path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
    }
}

TEST_CASE("m3 state worker treats a preference-only uncertain write as uncertain") {
    if (::geteuid() == 0) {
        MESSAGE("running as root: directory permissions cannot be enforced, io failure path skipped");
        return;
    }
    TempDir tmp;
    const media::StateDirectory dir =
        media::resolveStateDirectoryUnderRoot((tmp.path / "state").string());
    REQUIRE(dir.durable);
    const std::string libraryPath = dir.path + "/" + media::StateWorker::kLibraryFile;
    const std::string preferencesPath = dir.path + "/" + media::StateWorker::kPreferencesFile;
    media::TrackPreference first = preference(media::TrackKind::Audio);
    media::TrackPreference foreignPref = first;
    foreignPref.language = "spa";
    foreignPref.selectionRevision = 2;

    media::StateWorker worker(dir);
    worker.savePreference(first);
    const auto committed = waitResult(worker);
    REQUIRE(committed.has_value());
    REQUIRE(committed->outcome == media::StateOutcome::Applied);
    const std::string libraryBefore = readFile(libraryPath);

    // A sidecar written outside the worker: the preference list differs while
    // the committed entries are untouched. A failed save that adopted this
    // file must still be classified as uncertain rather than "nothing landed".
    media::LibraryStore foreign;
    REQUIRE(foreign.recordPreference(foreignPref));
    std::string error;
    REQUIRE(foreign.savePreferences(preferencesPath, error));
    const std::string foreignBytes = readFile(preferencesPath);

    std::error_code ec;
    std::filesystem::permissions(dir.path,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::replace, ec);
    media::TrackPreference attempted = first;
    attempted.language = "deu";
    attempted.selectionRevision = 3;
    worker.savePreference(attempted);
    const auto uncertain = waitResult(worker);
    REQUIRE(uncertain.has_value());
    CHECK(uncertain->outcome == media::StateOutcome::DurabilityUncertain);
    CHECK(uncertain->status == media::StoreStatus::DurabilityUncertain);
    CHECK(readFile(preferencesPath) == foreignBytes);
    CHECK(readFile(libraryPath) == libraryBefore);
    REQUIRE(uncertain->library != nullptr);
    const media::TrackPreference* adopted = uncertain->library->findPreference(
        first.mediaId, first.sourceId, media::TrackKind::Audio, first.profileScope);
    REQUIRE(adopted != nullptr);
    CHECK(adopted->language == "spa");

    // The uncertain store refuses further preference writes until flushed.
    worker.savePreference(attempted);
    const auto blocked = waitResult(worker);
    REQUIRE(blocked.has_value());
    CHECK(blocked->outcome == media::StateOutcome::Rejected);
    CHECK(blocked->status == media::StoreStatus::DurabilityUncertain);
    std::filesystem::permissions(dir.path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    worker.flush();
    const auto flushed = waitResult(worker);
    REQUIRE(flushed.has_value());
    REQUIRE(flushed->outcome == media::StateOutcome::Applied);
    worker.savePreference(attempted);
    const auto recovered = waitResult(worker);
    REQUIRE(recovered.has_value());
    CHECK(recovered->outcome == media::StateOutcome::Applied);
}


TEST_CASE("P0-9 subtitle controls round-trip in the preference sidecar and reset keeps the track") {
    TempDir tmp;
    media::LibraryStore store;
    std::string error;
    REQUIRE(store.load(tmp.file(), error));

    media::TrackPreference subtitlePref = preference(media::TrackKind::Subtitle);
    subtitlePref.language = "eng";
    subtitlePref.codec = "ass";
    subtitlePref.channelLayout.clear();
    subtitlePref.titleHint.clear();
    subtitlePref.stableTrackId = "sub-9";
    subtitlePref.subtitleDelayMs = 300;
    subtitlePref.subtitleSizeIndex = 4;
    subtitlePref.subtitleOffset = 2;
    subtitlePref.subtitleBackground = 0;
    REQUIRE(store.recordPreference(subtitlePref));
    const std::string preferencesPath = tmp.file("preferences.json");
    REQUIRE(store.savePreferences(preferencesPath, error));
    const std::string bytes = readFile(preferencesPath);
    CHECK(bytes.find("\"subtitleDelayMs\": 300") != std::string::npos);
    CHECK(bytes.find("\"subtitleSizeIndex\": 4") != std::string::npos);
    CHECK(bytes.find("\"subtitleOffset\": 2") != std::string::npos);
    CHECK(bytes.find("\"subtitleBackground\": 0") != std::string::npos);

    media::LibraryStore loaded;
    REQUIRE(loaded.load(tmp.file(), error));
    REQUIRE(loaded.loadPreferences(preferencesPath, error));
    const media::TrackPreference* stored = loaded.findPreference(
        subtitlePref.mediaId, subtitlePref.sourceId, media::TrackKind::Subtitle,
        media::kLocalProfileScope);
    REQUIRE(stored != nullptr);
    CHECK(*stored == subtitlePref);
    CHECK(stored->stableTrackId == "sub-9");

    // Reset writes the default overrides back while keeping the track record.
    media::TrackPreference reset = *stored;
    reset.subtitleDelayMs = 0;
    reset.subtitleSizeIndex = 1;
    reset.subtitleOffset = 0;
    reset.subtitleBackground = 1;
    REQUIRE(loaded.recordPreference(reset));
    REQUIRE(loaded.savePreferences(preferencesPath, error));
    media::LibraryStore afterReset;
    REQUIRE(afterReset.load(tmp.file(), error));
    REQUIRE(afterReset.loadPreferences(preferencesPath, error));
    const media::TrackPreference* kept = afterReset.findPreference(
        reset.mediaId, reset.sourceId, media::TrackKind::Subtitle, media::kLocalProfileScope);
    REQUIRE(kept != nullptr);
    CHECK(kept->stableTrackId == "sub-9");
    CHECK(kept->subtitleDelayMs == 0);
    CHECK(kept->subtitleSizeIndex == 1);

    // Out-of-range overrides are refused before they can poison the sidecar.
    media::TrackPreference bad = reset;
    bad.subtitleDelayMs = 10'001;
    CHECK_FALSE(afterReset.recordPreference(bad));
    bad = reset;
    bad.subtitleSizeIndex = 5;
    CHECK_FALSE(afterReset.recordPreference(bad));
    bad = reset;
    bad.subtitleOffset = 3;
    CHECK_FALSE(afterReset.recordPreference(bad));
    bad = reset;
    bad.subtitleBackground = -1;
    CHECK_FALSE(afterReset.recordPreference(bad));
}
