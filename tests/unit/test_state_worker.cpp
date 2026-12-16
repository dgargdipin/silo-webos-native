#include <doctest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "media/json_store.hpp"
#include "media/library_store.hpp"
#include "media/redact.hpp"
#include "media/sources_model.hpp"
#include "media/state_directory.hpp"
#include "media/state_worker.hpp"

namespace {

using namespace std::chrono_literals;

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() / ("silo-state-worker-" +
                                                         std::to_string(::getpid()) + "-" +
                                                         std::to_string(++counter));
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
    std::string sub(const std::string& name) const { return (path / name).string(); }
};

struct TestClock {
    std::atomic<int64_t> nowMs{0};
    std::function<int64_t()> fn() {
        return [this] { return nowMs.load(); };
    }
};

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeFile(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

void setMode(const std::filesystem::path& path, std::filesystem::perms perms) {
    std::error_code ec;
    std::filesystem::permissions(path, perms, std::filesystem::perm_options::replace, ec);
}

// A verified directory under the test root, exactly like production resolves it.
media::StateDirectory durableDir(const TempDir& tmp) {
    return media::resolveStateDirectoryUnderRoot(tmp.sub("state"));
}

media::StateDirectory sessionOnlyDir() {
    media::StateDirectory dir;
    dir.error = "no verified private state directory (session-only): test";
    return dir;
}

std::string libraryPath(const media::StateDirectory& dir) {
    return dir.path + "/" + media::StateWorker::kLibraryFile;
}

std::optional<media::SourceCommit> waitSourceCommit(media::StateWorker& worker) {
    for (int attempt = 0; attempt < 5000; ++attempt) {
        if (auto commit = worker.takeSourceCommit()) return commit;
        std::this_thread::sleep_for(1ms);
    }
    return std::nullopt;
}

std::optional<media::StateResult> waitResult(media::StateWorker& worker) {
    for (int attempt = 0; attempt < 5000; ++attempt) {
        if (auto result = worker.poll()) return result;
        std::this_thread::sleep_for(1ms);
    }
    return std::nullopt;
}

// Polls until the worker has been quiet for a while, so shutdown drains are
// observed without a fixed sleep per result.
std::vector<media::StateResult> drainQuiet(media::StateWorker& worker) {
    std::vector<media::StateResult> results;
    int quiet = 0;
    for (int attempt = 0; attempt < 4000 && quiet < 100; ++attempt) {
        if (auto result = worker.poll()) {
            results.push_back(std::move(*result));
            quiet = 0;
        } else {
            ++quiet;
            std::this_thread::sleep_for(1ms);
        }
    }
    return results;
}

// These checkpoints model a resource whose bytes a strong validator proved;
// the uncertain and unobserved cases below state their own strength.
media::ProgressUpdate progress(const std::string& id, uint64_t revision, int64_t positionNs,
                               int64_t durationNs, int64_t observedAtMs,
                               media::IdentityStrength identityStrength =
                                   media::IdentityStrength::Verified) {
    media::ProgressUpdate update;
    update.id = id;
    update.title = "Title";
    update.sourceUri = "http://host/a.mkv";
    update.identityStrength = identityStrength;
    update.positionNs = positionNs;
    update.durationNs = durationNs;
    update.revision = revision;
    update.observedAtMs = observedAtMs;
    return update;
}

media::CompletionUpdate completion(const std::string& id, uint64_t revision, int64_t durationNs,
                                   int64_t completedAtMs,
                                   media::IdentityStrength identityStrength =
                                       media::IdentityStrength::Verified) {
    media::CompletionUpdate update;
    update.id = id;
    update.title = "Title";
    update.sourceUri = "http://host/a.mkv";
    update.identityStrength = identityStrength;
    update.durationNs = durationNs;
    update.revision = revision;
    update.completedAtMs = completedAtMs;
    return update;
}

} // namespace

TEST_CASE("m3 state worker refuses mutations on a corrupt store until reset") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    const std::string path = libraryPath(dir);
    const std::string corrupt = "{ this is not json";
    writeFile(path, corrupt);

    media::StateWorker worker(dir);
    worker.load();
    const auto loaded = waitResult(worker);
    REQUIRE(loaded.has_value());
    CHECK(loaded->outcome == media::StateOutcome::Failed);
    CHECK(loaded->status == media::StoreStatus::Corrupt);
    CHECK(loaded->error.find("corrupt") != std::string::npos);

    worker.checkpoint(progress("ether:item-1:rel-1", 1, 100, 1000, 1000));
    const auto refused = waitResult(worker);
    REQUIRE(refused.has_value());
    CHECK(refused->outcome == media::StateOutcome::Rejected);
    CHECK(refused->status == media::StoreStatus::Corrupt);
    CHECK(refused->error.find("reset") != std::string::npos);
    CHECK(readFile(path) == corrupt); // never replaced without an explicit reset

    worker.reset();
    const auto reset = waitResult(worker);
    REQUIRE(reset.has_value());
    CHECK(reset->outcome == media::StateOutcome::Applied);

    worker.checkpoint(progress("ether:item-1:rel-1", 2, 100, 1000, 1000));
    const auto applied = waitResult(worker);
    REQUIRE(applied.has_value());
    CHECK(applied->outcome == media::StateOutcome::Applied);
    REQUIRE(applied->library != nullptr);
    REQUIRE(applied->library->find("ether:item-1:rel-1") != nullptr);
    CHECK(readFile(path) != corrupt);

    media::LibraryStore reopened;
    std::string error;
    REQUIRE(reopened.load(path, error));
    REQUIRE(reopened.find("ether:item-1:rel-1") != nullptr);
    CHECK(reopened.checkpoint("ether:item-1:rel-1") == media::Checkpoint{100, 1000});
}

TEST_CASE("m3 state worker reports a failed save and keeps the previous file") {
    if (::geteuid() == 0) {
        MESSAGE("running as root: directory permissions cannot be enforced, io failure path skipped");
        return;
    }
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    const std::string path = libraryPath(dir);

    media::StateWorker worker(dir);
    worker.checkpoint(progress("media-1", 1, 50, 100, 1000));
    const auto applied = waitResult(worker);
    REQUIRE(applied.has_value());
    REQUIRE(applied->outcome == media::StateOutcome::Applied);
    const std::string before = readFile(path);
    REQUIRE_FALSE(before.empty());

    setMode(dir.path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    worker.checkpoint(progress("media-1", 2, 60, 100, 2000));
    const auto failed = waitResult(worker);
    REQUIRE(failed.has_value());
    CHECK(failed->outcome == media::StateOutcome::Failed);
    CHECK(failed->status == media::StoreStatus::WriteFailed);
    CHECK_FALSE(failed->error.empty());
    CHECK(readFile(path) == before);
    setMode(dir.path, std::filesystem::perms::owner_all);

    // The failed checkpoint is not part of the committed state.
    REQUIRE(failed->library != nullptr);
    REQUIRE(failed->library->find("media-1") != nullptr);
    CHECK(failed->library->find("media-1")->positionNs == 50);
}

TEST_CASE("m3 state worker adopts the store's own state when a save is uncertain and blocks it") {
    if (::geteuid() == 0) {
        MESSAGE("running as root: directory permissions cannot be enforced, io failure path skipped");
        return;
    }
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    const std::string path = libraryPath(dir);

    media::StateWorker worker(dir);
    worker.checkpoint(progress("media-1", 1, 50, 100, 1000));
    const auto committed = waitResult(worker);
    REQUIRE(committed.has_value());
    REQUIRE(committed->outcome == media::StateOutcome::Applied);

    // A document the worker did not write: after the next save fails the
    // destination no longer matches the committed state, so nothing about
    // durability can be claimed.
    media::LibraryStore foreign;
    foreign.recordProgress("other", "Other", "http://host/other.mkv", media::IdentityStrength::Verified, 5, 10, 1);
    std::string error;
    REQUIRE(foreign.save(path, error));
    const std::string foreignBytes = readFile(path);

    setMode(dir.path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    worker.checkpoint(progress("media-1", 2, 60, 100, 2000));
    const auto uncertain = waitResult(worker);
    REQUIRE(uncertain.has_value());
    CHECK(uncertain->outcome == media::StateOutcome::DurabilityUncertain);
    CHECK(uncertain->status == media::StoreStatus::DurabilityUncertain);
    CHECK_FALSE(uncertain->error.empty());
    CHECK(readFile(path) == foreignBytes);

    // The committed view is what the store actually holds, not the older
    // in-memory list: keeping the old one is what lets the next mutation
    // overwrite a rename that already reached the disk.
    REQUIRE(uncertain->library != nullptr);
    REQUIRE(uncertain->library->find("other") != nullptr);
    CHECK(uncertain->library->find("media-1") == nullptr);

    // ...and further mutations of that store are refused until it is verified.
    worker.checkpoint(progress("media-1", 3, 70, 100, 3000));
    const auto blocked = waitResult(worker);
    REQUIRE(blocked.has_value());
    CHECK(blocked->outcome == media::StateOutcome::Rejected);
    CHECK(blocked->status == media::StoreStatus::DurabilityUncertain);
    CHECK(blocked->error.find("durability-uncertain") != std::string::npos);
    CHECK(blocked->error.find("flush") != std::string::npos);
    CHECK(readFile(path) == foreignBytes);

    setMode(dir.path, std::filesystem::perms::owner_all);
    worker.flush();
    const auto flushed = waitResult(worker);
    REQUIRE(flushed.has_value());
    REQUIRE(flushed->outcome == media::StateOutcome::Applied);
    CHECK(readFile(path).find("other") != std::string::npos); // the adopted state landed

    worker.checkpoint(progress("media-1", 4, 70, 100, 3000));
    const auto recovered = waitResult(worker);
    REQUIRE(recovered.has_value());
    CHECK(recovered->outcome == media::StateOutcome::Applied);
    CHECK(recovered->library->find("media-1")->positionNs == 70);
}

TEST_CASE("m3 state worker loads existing stores before running a mutation") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    {
        media::StateWorker first(dir);
        first.addSource("https://a.example/one");
        const auto added = waitResult(first);
        REQUIRE(added.has_value());
        REQUIRE(added->outcome == media::StateOutcome::Applied);
    }

    // A second worker that never calls load() must see the store on disk.
    media::StateWorker second(dir);
    second.addSource("https://b.example/two");
    const auto added = waitResult(second);
    REQUIRE(added.has_value());
    REQUIRE(added->outcome == media::StateOutcome::Applied);
    REQUIRE(added->sources != nullptr);
    REQUIRE(added->sources->sources().size() == 2);
    CHECK(added->sources->sources()[0].uri == "https://a.example/one");
    CHECK(added->sources->sources()[1].uri == "https://b.example/two");

    media::SourcesModel reopened;
    std::string error;
    REQUIRE(reopened.load(dir.path + "/" + media::StateWorker::kSourcesFile, error));
    REQUIRE(reopened.sources().size() == 2);
    CHECK(reopened.sources()[0].uri == "https://a.example/one");
}

TEST_CASE("m3 state worker cannot replace a store it has not loaded") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    const std::string path = libraryPath(dir);

    media::LibraryStore existing;
    existing.recordCompletion("media-9", "Nine", "http://host/9.mkv", 900, 500);
    std::string error;
    REQUIRE(existing.save(path, error));

    // A flush before any explicit load() must write what is on disk, not an
    // empty model.
    {
        media::StateWorker worker(dir);
        worker.flush();
        const auto flushed = waitResult(worker);
        REQUIRE(flushed.has_value());
        REQUIRE(flushed->outcome == media::StateOutcome::Applied);
        REQUIRE(flushed->library != nullptr);
        CHECK(flushed->library->find("media-9") != nullptr);
        CHECK(readFile(path).find("media-9") != std::string::npos);
    }

    // A store that could not be read is never replaced by a flush, even one
    // issued before the caller ever asked for a load.
    const std::string corrupt = "{ this is not json";
    writeFile(path, corrupt);
    {
        media::StateWorker worker(dir);
        worker.flush();
        const auto flushed = waitResult(worker);
        REQUIRE(flushed.has_value());
        CHECK(flushed->outcome == media::StateOutcome::Rejected);
        CHECK(flushed->status == media::StoreStatus::Corrupt);
        CHECK(readFile(path) == corrupt);
    }
}

TEST_CASE("m3 state worker ignores a stale checkpoint after completion") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    media::StateWorker worker(dir);
    worker.checkpoint(progress("media-1", 1, 40, 100, 1000));
    const auto checkpoint = waitResult(worker);
    REQUIRE(checkpoint.has_value());
    REQUIRE(checkpoint->outcome == media::StateOutcome::Applied);
    worker.complete(completion("media-1", 2, 100, 2000));
    const auto complete = waitResult(worker);
    REQUIRE(complete.has_value());
    REQUIRE(complete->outcome == media::StateOutcome::Applied);
    REQUIRE(complete->library->find("media-1") != nullptr);
    CHECK(complete->library->find("media-1")->watched);
    CHECK(complete->library->find("media-1")->positionNs == 100);

    // Not newer than the completion: the completion dominates.
    worker.checkpoint(progress("media-1", 2, 50, 100, 3000));
    const auto stale = waitResult(worker);
    REQUIRE(stale.has_value());
    CHECK(stale->outcome == media::StateOutcome::Ignored);
    CHECK(stale->error.find("stale") != std::string::npos);
    CHECK(stale->library->find("media-1")->watched);
    CHECK(stale->library->find("media-1")->positionNs == 100);

    // A genuinely newer replay can re-open the item.
    worker.checkpoint(progress("media-1", 3, 10, 100, 3000));
    const auto replay = waitResult(worker);
    REQUIRE(replay.has_value());
    CHECK(replay->outcome == media::StateOutcome::Applied);
    CHECK_FALSE(replay->library->find("media-1")->watched);
    CHECK(replay->library->find("media-1")->positionNs == 10);
}

TEST_CASE("m3 state worker applies a newer revision after the clock jumps back") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    media::StateWorker worker(dir);
    worker.checkpoint(progress("media-1", 7, 30, 100, 9000));
    const auto first = waitResult(worker);
    REQUIRE(first.has_value());
    REQUIRE(first->outcome == media::StateOutcome::Applied);

    // The television's wall clock moved backwards: the monotonic revision still
    // orders the update, so it applies and its timestamp is recorded as given.
    worker.checkpoint(progress("media-1", 8, 40, 100, 1000));
    const auto second = waitResult(worker);
    REQUIRE(second.has_value());
    CHECK(second->outcome == media::StateOutcome::Applied);
    CHECK(second->library->find("media-1")->positionNs == 40);
    CHECK(second->library->find("media-1")->updatedAtMs == 1000);

    media::LibraryStore reopened;
    std::string error;
    REQUIRE(reopened.load(libraryPath(dir), error));
    REQUIRE(reopened.find("media-1") != nullptr);
    CHECK(reopened.find("media-1")->positionNs == 40);
}

TEST_CASE("m3 state worker upserts a first-play completion") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    media::StateWorker worker(dir);
    worker.complete(completion("ether:item-7:rel-2", 1, 1000, 1000));
    const auto complete = waitResult(worker);
    REQUIRE(complete.has_value());
    REQUIRE(complete->outcome == media::StateOutcome::Applied);
    REQUIRE(complete->library->find("ether:item-7:rel-2") != nullptr);
    CHECK(complete->library->find("ether:item-7:rel-2")->watched);
    CHECK(complete->library->find("ether:item-7:rel-2")->positionNs == 1000);
    CHECK_FALSE(complete->library->checkpoint("ether:item-7:rel-2").has_value());

    media::LibraryStore reopened;
    std::string error;
    REQUIRE(reopened.load(libraryPath(dir), error));
    REQUIRE(reopened.find("ether:item-7:rel-2") != nullptr);
    CHECK(reopened.find("ether:item-7:rel-2")->watched);
}

TEST_CASE("m3 state worker persists source add and remove") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    const std::string mediaFile = tmp.sub("movie.mkv");
    writeFile(mediaFile, "x");

    media::StateWorker worker(dir);
    worker.addSource("http://host/a.mkv");
    const auto first = waitResult(worker);
    REQUIRE(first.has_value());
    REQUIRE(first->outcome == media::StateOutcome::Applied);
    REQUIRE(first->sources->sources().size() == 1);

    worker.addSource(mediaFile);
    const auto second = waitResult(worker);
    REQUIRE(second.has_value());
    REQUIRE(second->outcome == media::StateOutcome::Applied);
    REQUIRE(second->sources->sources().size() == 2);
    const std::string identity = second->sources->sources().back().resourceIdentity;
    REQUIRE_FALSE(identity.empty());

    worker.addSource(mediaFile);
    const auto duplicate = waitResult(worker);
    REQUIRE(duplicate.has_value());
    CHECK(duplicate->outcome == media::StateOutcome::Rejected);
    CHECK(duplicate->error.find("already") != std::string::npos);

    // Removal accepts the stable resource identity, not just the URI.
    worker.removeSource(identity);
    const auto removed = waitResult(worker);
    REQUIRE(removed.has_value());
    CHECK(removed->outcome == media::StateOutcome::Applied);
    REQUIRE(removed->sources->sources().size() == 1);
    CHECK(removed->sources->sources()[0].uri == "http://host/a.mkv");

    worker.removeSource(identity);
    const auto missing = waitResult(worker);
    REQUIRE(missing.has_value());
    CHECK(missing->outcome == media::StateOutcome::Rejected);
    CHECK(missing->error.find("no such source") != std::string::npos);

    media::SourcesModel reloaded;
    std::string error;
    REQUIRE(reloaded.load(dir.path + "/" + media::StateWorker::kSourcesFile, error));
    REQUIRE(reloaded.sources().size() == 1);
    CHECK(reloaded.sources()[0].uri == "http://host/a.mkv");
}

TEST_CASE("m3 state worker keeps working session-only without claiming durability") {
    const media::StateDirectory dir = sessionOnlyDir();
    REQUIRE_FALSE(dir.durable);

    media::StateWorker worker(dir);
    worker.load();
    const auto loaded = waitResult(worker);
    REQUIRE(loaded.has_value());
    CHECK(loaded->outcome == media::StateOutcome::SessionOnly);
    CHECK(loaded->status == media::StoreStatus::Absent);
    CHECK(loaded->error.find("session-only") != std::string::npos);

    worker.checkpoint(progress("media-1", 1, 25, 100, 1000));
    const auto checkpoint = waitResult(worker);
    REQUIRE(checkpoint.has_value());
    CHECK(checkpoint->outcome == media::StateOutcome::SessionOnly);
    REQUIRE(checkpoint->library->find("media-1") != nullptr);
    CHECK(checkpoint->library->find("media-1")->positionNs == 25);

    worker.addSource("http://host/a.mkv");
    const auto added = waitResult(worker);
    REQUIRE(added.has_value());
    CHECK(added->outcome == media::StateOutcome::SessionOnly);
    REQUIRE(added->sources->sources().size() == 1);

    worker.complete(completion("media-1", 2, 100, 2000));
    const auto complete = waitResult(worker);
    REQUIRE(complete.has_value());
    CHECK(complete->outcome == media::StateOutcome::SessionOnly);
    CHECK(complete->library->find("media-1")->watched);

    worker.flush();
    const auto flushed = waitResult(worker);
    REQUIRE(flushed.has_value());
    CHECK(flushed->outcome == media::StateOutcome::SessionOnly);
    CHECK(flushed->status == media::StoreStatus::Ok);
}

TEST_CASE("m3 state worker drains queued writes on shutdown and reports them") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    media::StateWorker worker(dir);
    for (uint64_t revision = 1; revision <= 5; ++revision)
        worker.checkpoint(progress("media-1", revision, static_cast<int64_t>(revision) * 10, 100,
                                   static_cast<int64_t>(revision) * 1000));
    worker.requestShutdown();

    // Requests after shutdown are answered, never executed.
    worker.checkpoint(progress("media-2", 1, 5, 10, 9000));

    const std::vector<media::StateResult> drained = drainQuiet(worker);
    std::size_t applied = 0;
    std::size_t rejected = 0;
    for (const media::StateResult& result : drained) {
        if (result.outcome == media::StateOutcome::Applied) ++applied;
        if (result.outcome == media::StateOutcome::Rejected &&
            result.error.find("shutting down") != std::string::npos)
            ++rejected;
    }
    CHECK(applied == 5);
    CHECK(rejected == 1);

    media::LibraryStore reopened;
    std::string error;
    REQUIRE(reopened.load(libraryPath(dir), error));
    REQUIRE(reopened.find("media-1") != nullptr);
    CHECK(reopened.find("media-1")->positionNs == 50); // the last queued write landed
    CHECK(reopened.find("media-2") == nullptr);
}

TEST_CASE("m3 state worker bounded shutdown observes exit and joins") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    media::StateWorker worker(dir);
    worker.load();
    const auto loaded = waitResult(worker);
    REQUIRE(loaded.has_value());
    CHECK_FALSE(worker.stopped());
    CHECK_FALSE(worker.joinIfStopped()); // never claim a live worker is joined

    worker.requestShutdown();
    for (int attempt = 0; attempt < 5000 && !worker.stopped(); ++attempt)
        std::this_thread::sleep_for(1ms);
    REQUIRE(worker.stopped());
    CHECK(worker.joinIfStopped());
    // A queued shutdown request is refused after the drain, never executed.
    worker.checkpoint(progress("after-shutdown", 1, 10, 100, 1000));
    const auto refused = waitResult(worker);
    REQUIRE(refused.has_value());
    CHECK(refused->outcome == media::StateOutcome::Rejected);
}

TEST_CASE("m3 state worker bounds retained results and expires them by age") {
    TestClock clock;
    // A small retained bound keeps the drop-oldest behaviour observable.
    media::StateWorker bounded(sessionOnlyDir(), clock.fn(), 3);
    std::vector<media::StateRequestId> ids;
    for (int i = 0; i < 6; ++i) ids.push_back(bounded.load());
    bounded.requestShutdown();
    // Session-only loads finish at once; not polling yet keeps the retained set
    // at its bound instead of racing the reader.
    std::this_thread::sleep_for(50ms);
    std::vector<media::StateResult> retained;
    while (auto result = bounded.poll()) retained.push_back(std::move(*result));
    REQUIRE(retained.size() == 3);
    CHECK(retained[0].id == ids[3]);
    CHECK(retained[2].id == ids[5]);

    TestClock aged;
    media::StateWorker worker(sessionOnlyDir(), aged.fn());
    worker.load();
    std::this_thread::sleep_for(50ms); // let the load finish without consuming it
    aged.nowMs.store(media::StateWorker::kResultTtlMs);
    CHECK_FALSE(worker.poll().has_value());
}

TEST_CASE("m3 state worker reopens cleanly after a failed save") {
    if (::geteuid() == 0) {
        MESSAGE("running as root: directory permissions cannot be enforced, io failure path skipped");
        return;
    }
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    {
        media::StateWorker worker(dir);
        worker.checkpoint(progress("media-1", 1, 40, 100, 1000));
        const auto applied = waitResult(worker);
        REQUIRE(applied.has_value());
        REQUIRE(applied->outcome == media::StateOutcome::Applied);

        setMode(dir.path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
        worker.checkpoint(progress("media-1", 2, 90, 100, 2000));
        const auto failed = waitResult(worker);
        REQUIRE(failed.has_value());
        CHECK(failed->outcome == media::StateOutcome::Failed);
        setMode(dir.path, std::filesystem::perms::owner_all);
    }

    media::StateWorker reopened(dir);
    reopened.load();
    const auto loaded = waitResult(reopened);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->outcome == media::StateOutcome::Applied);
    REQUIRE(loaded->library->find("media-1") != nullptr);
    CHECK(loaded->library->find("media-1")->positionNs == 40); // only the committed write

    reopened.checkpoint(progress("media-1", 2, 90, 100, 3000));
    const auto recovered = waitResult(reopened);
    REQUIRE(recovered.has_value());
    CHECK(recovered->outcome == media::StateOutcome::Applied);
    CHECK(recovered->library->find("media-1")->positionNs == 90);
}

TEST_CASE("m3 state worker keeps a network checkpoint keyed by a proved identity") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    // The delivery URI expires and carries a credential; the identity the probe
    // proved does not. The binding keys every durable fact to that identity, so
    // the checkpoint is found again after a restart while the URI is gone.
    const std::string uri = "http://cdn.example/film.mkv?token=s3cr3t";
    const std::string identity = media::mediaIdentity(uri, "9f3c-probe-digest");
    REQUIRE(identity == "9f3c-probe-digest");
    {
        media::StateWorker worker(dir);
        media::ProgressUpdate update = progress(identity, 1, 40, 100, 1000);
        update.sourceUri = media::redactUri(uri);
        worker.checkpoint(std::move(update));
        const auto result = waitResult(worker);
        REQUIRE(result.has_value());
        CHECK(result->outcome == media::StateOutcome::Applied);
    }

    media::StateWorker restarted(dir);
    restarted.load();
    const auto loaded = waitResult(restarted);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->library != nullptr);
    REQUIRE(loaded->library->checkpoint(identity).has_value());
    CHECK(loaded->library->checkpoint(identity)->positionNs == 40);
    // The stored delivery path is redacted: the credential never reaches disk.
    CHECK(readFile(libraryPath(dir)).find("s3cr3t") == std::string::npos);
}

TEST_CASE("m3 state worker keys an uncertain checkpoint to an uncertain record") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    // A link whose server sent no validator: the identity is length-only, so the
    // record says so and the position is still an offerable one.
    const std::string uri = "http://cdn.example/no-validator.mkv?token=s3cr3t";
    const std::string identity = media::mediaIdentity(uri, "a1b2-length-only-digest");
    REQUIRE(identity == "a1b2-length-only-digest");
    {
        media::StateWorker worker(dir);
        media::ProgressUpdate update =
            progress(identity, 1, 40, 100, 1000, media::IdentityStrength::Uncertain);
        update.sourceUri = media::redactUri(uri);
        worker.checkpoint(std::move(update));
        const auto result = waitResult(worker);
        REQUIRE(result.has_value());
        CHECK(result->outcome == media::StateOutcome::Applied);
        REQUIRE(result->library != nullptr);
        REQUIRE(result->library->find(identity) != nullptr);
        CHECK(result->library->find(identity)->identityStrength ==
              media::IdentityStrength::Uncertain);
    }
    // The record says which evidence it is worth, and the locator's credential
    // is nowhere in it (the entry keeps the redacted delivery path, the digest
    // is what identifies the bytes).
    const std::string bytes = readFile(libraryPath(dir));
    CHECK(bytes.find("\"identityStrength\": \"uncertain\"") != std::string::npos);
    CHECK(bytes.find("s3cr3t") == std::string::npos);
}

TEST_CASE("m3 state worker refuses an identity whose strength was not observed") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    media::StateWorker worker(dir);
    // No strength stated is no evidence stated: never a verified default.
    media::ProgressUpdate update = progress("media-1", 1, 25, 100, 1000);
    update.identityStrength = media::IdentityStrength::Unknown;
    worker.checkpoint(std::move(update));
    const auto rejected = waitResult(worker);
    REQUIRE(rejected.has_value());
    CHECK(rejected->outcome == media::StateOutcome::Rejected);
    CHECK(rejected->error.find("strength") != std::string::npos);
    REQUIRE(rejected->library != nullptr);
    CHECK_FALSE(rejected->library->find("media-1") != nullptr);
}

TEST_CASE("m3 state worker refuses a completion on an uncertain identity") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    media::StateWorker worker(dir);
    // A weak identity may offer a resume point.
    worker.checkpoint(progress("media-1", 1, 90, 100, 1000, media::IdentityStrength::Uncertain));
    const auto applied = waitResult(worker);
    REQUIRE(applied.has_value());
    REQUIRE(applied->outcome == media::StateOutcome::Applied);
    // It may not retire one: finishing the film is a claim about the resource,
    // so the end of a weak attempt leaves the resume point alone.
    worker.complete(completion("media-1", 2, 100, 2000, media::IdentityStrength::Uncertain));
    const auto refused = waitResult(worker);
    REQUIRE(refused.has_value());
    CHECK(refused->outcome == media::StateOutcome::Rejected);
    CHECK(refused->error.find("unverified identity") != std::string::npos);
    REQUIRE(refused->library != nullptr);
    REQUIRE(refused->library->find("media-1") != nullptr);
    CHECK_FALSE(refused->library->find("media-1")->watched);
    CHECK(refused->library->checkpoint("media-1") == media::Checkpoint{90, 100});
}

TEST_CASE("m3 state worker makes a checkpoint visible only when its result commits") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);

    media::StateWorker worker(dir);
    worker.load();
    const auto loaded = waitResult(worker);
    REQUIRE(loaded.has_value());
    // The binding's one authoritative mirror: a committed library snapshot,
    // replaced only by a result the worker produced.
    std::shared_ptr<const media::LibraryStore> mirror = loaded->library;
    REQUIRE(mirror != nullptr);
    CHECK_FALSE(mirror->checkpoint("media-1").has_value());

    worker.checkpoint(progress("media-1", 1, 25, 100, 1000));
    // Queued is not committed: the mirror has nothing to resume from, and it
    // cannot change behind a resume decision taken on this thread.
    CHECK_FALSE(mirror->checkpoint("media-1").has_value());

    const auto applied = waitResult(worker);
    REQUIRE(applied.has_value());
    REQUIRE(applied->outcome == media::StateOutcome::Applied);
    mirror = applied->library;
    REQUIRE(mirror->checkpoint("media-1").has_value());
    CHECK(mirror->checkpoint("media-1")->positionNs == 25);
}

TEST_CASE("m3 a post-rename sources failure is durability-uncertain and adopts the disk state") {
    TempDir tmp;
    const media::StateDirectory dir = durableDir(tmp);
    REQUIRE(dir.durable);
    const std::string path = dir.path + "/" + media::StateWorker::kSourcesFile;

    media::StateWorker worker(dir);
    worker.addSource("http://host/a.mkv");
    const auto first = waitResult(worker);
    REQUIRE(first.has_value());
    REQUIRE(first->outcome == media::StateOutcome::Applied);
    REQUIRE(waitSourceCommit(worker).has_value()); // its commit is spent here

    // The rename lands and only its barrier fails, so the file already lists B.
    media::setWriteFault(media::WriteFault::AfterRename);
    worker.addSource("http://host/b.mkv");
    const auto uncertain = waitResult(worker);
    media::setWriteFault(media::WriteFault::None);
    REQUIRE(uncertain.has_value());
    CHECK(uncertain->outcome == media::StateOutcome::DurabilityUncertain);
    CHECK(uncertain->status == media::StoreStatus::DurabilityUncertain);

    // The commit carries the state the store actually has, never the older one.
    const auto commit = waitSourceCommit(worker);
    REQUIRE(commit.has_value());
    CHECK(commit->outcome == media::SourceOutcome::DurabilityUncertain);
    REQUIRE(commit->sources != nullptr);
    REQUIRE(commit->sources->sources().size() == 2);
    CHECK(commit->sources->sources()[1].uri == "http://host/b.mkv");

    // Disk, committed store and commit agree.
    media::SourcesModel onDisk;
    std::string error;
    REQUIRE(onDisk.load(path, error));
    REQUIRE(onDisk.sources().size() == 2);
    CHECK(onDisk.sources()[1].uri == "http://host/b.mkv");

    // The uncertain store refuses the next write instead of replacing the file
    // that is already there.
    worker.addSource("http://host/c.mkv");
    const auto blocked = waitResult(worker);
    REQUIRE(blocked.has_value());
    CHECK(blocked->outcome == media::StateOutcome::Rejected);
    CHECK(blocked->error.find("durability-uncertain") != std::string::npos);
    const auto blockedCommit = waitSourceCommit(worker);
    REQUIRE(blockedCommit.has_value());
    CHECK(blockedCommit->outcome == media::SourceOutcome::Rejected);
    REQUIRE(blockedCommit->sources != nullptr);
    CHECK(blockedCommit->sources->sources().size() == 2);

    // Reconciled by a flush, then writes apply again and the disk follows.
    worker.flush();
    const auto flushed = waitResult(worker);
    REQUIRE(flushed.has_value());
    REQUIRE(flushed->outcome == media::StateOutcome::Applied);
    worker.addSource("http://host/c.mkv");
    const auto recovered = waitResult(worker);
    REQUIRE(recovered.has_value());
    CHECK(recovered->outcome == media::StateOutcome::Applied);
    media::SourcesModel rereloaded;
    REQUIRE(rereloaded.load(path, error));
    REQUIRE(rereloaded.sources().size() == 3);
    CHECK(rereloaded.sources()[2].uri == "http://host/c.mkv");
}

TEST_CASE("m3 a session-only worker reports source mutations session-only, never applied") {
    const media::StateDirectory dir = sessionOnlyDir();
    REQUIRE_FALSE(dir.durable);

    media::StateWorker worker(dir);
    worker.addSource("http://host/a.mkv");
    const auto commit = waitSourceCommit(worker);
    REQUIRE(commit.has_value());
    CHECK(commit->outcome == media::SourceOutcome::SessionOnly);
    CHECK_FALSE(commit->error.empty());
    REQUIRE(commit->sources != nullptr);
    REQUIRE(commit->sources->sources().size() == 1);
    CHECK(worker.sourcesSnapshot()->sources().size() == 1);
}
