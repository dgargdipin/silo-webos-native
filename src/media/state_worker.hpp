#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

#include "media/library_store.hpp"
#include "media/sources_model.hpp"
#include "media/state_directory.hpp"

namespace media {

using StateRequestId = uint64_t;

// One observed playback checkpoint. `id` is a stable media identity (see
// mediaIdentity() or a catalogue id), never a URL. `positionNs` is an observed
// presentation time (< 0 means "not observed" and is rejected). `revision`
// orders updates of the same id within this process: an update whose revision
// is not newer than the last applied one is ignored, so a delayed checkpoint
// can never undo a completion.
struct ProgressUpdate {
    std::string id;
    std::string title;
    std::string sourceUri;
    int64_t positionNs = -1;
    int64_t durationNs = 0;
    uint64_t revision = 0;
    int64_t observedAtMs = 0; // when the position was observed; 0 = now
};

// Natural end of playback. Completion is an upsert, so a first play that ends
// before any checkpoint still records the item as watched.
struct CompletionUpdate {
    std::string id;
    std::string title;
    std::string sourceUri;
    int64_t durationNs = 0;
    uint64_t revision = 0;
    int64_t completedAtMs = 0; // 0 = now
};

enum class StateOutcome {
    Applied,   // committed to the worker's state; `durable` says whether that is on disk
    Ignored,   // stale ordering: the previous state was kept, nothing was written
    Rejected,  // invalid request or blocked store: nothing changed
    Failed,    // the write failed; the previous state and file were kept
    Uncertain, // the write may or may not have landed; nothing is claimed
};

// Outcome of one request. `status` is the store status of the operation;
// `durable` describes the worker (a verified directory exists), not the
// individual request. `library`/`sources` are the committed state when the
// request finished, shared and immutable, and are null only when the request
// was never executed (backlog full or worker already shut down).
struct StateResult {
    StateRequestId id = 0;
    uint64_t revision = 0;
    StateOutcome outcome = StateOutcome::Rejected;
    StoreStatus status = StoreStatus::Ok;
    bool durable = false;
    std::string error;
    std::shared_ptr<const LibraryStore> library;
    std::shared_ptr<const SourcesModel> sources;
};

// Serializes every library/sources mutation onto its own thread. Callers only
// enqueue a request and poll for bounded results; disk I/O never happens on the
// calling thread. One mutation is executed at a time, so two writers cannot
// interleave, and a result is only Applied when the mutation is part of the
// committed state (persisted when `durable`).
class StateWorker {
public:
    // A bounded backlog: when full, a request is answered immediately instead
    // of blocking the frame thread.
    static constexpr std::size_t kMaxPendingRequests = 64;
    static constexpr std::size_t kMaxRetainedResults = 256;
    static constexpr int64_t kResultTtlMs = 60'000;

    static constexpr const char* kLibraryFile = "library.json";
    static constexpr const char* kSourcesFile = "sources.json";

    // `directory` comes from resolveStateDirectory(). durable == false means
    // session-only: nothing is read or written, every mutation still applies in
    // memory and reports durable == false. `nowMs` may be called from the
    // worker and from caller threads, so it must be thread-safe.
    explicit StateWorker(StateDirectory directory, std::function<int64_t()> nowMs = {},
                         std::size_t maxRetainedResults = kMaxRetainedResults);
    ~StateWorker(); // requests shutdown and joins the worker

    StateWorker(const StateWorker&) = delete;
    StateWorker& operator=(const StateWorker&) = delete;

    StateRequestId load();
    StateRequestId addSource(std::string uri);
    StateRequestId removeSource(std::string sourceIdOrUri);
    StateRequestId checkpoint(ProgressUpdate update);
    StateRequestId complete(CompletionUpdate update);
    StateRequestId flush();
    // Discards only the stores whose load failed, so a corrupt file can be
    // replaced by a later mutation; every other store is kept.
    StateRequestId reset();

    // Non-blocking. Results are expired by age and retained up to the
    // configured bound; the oldest are dropped first.
    std::optional<StateResult> poll();
    // Processes everything already queued, then stops. Results stay pollable.
    void requestShutdown();

private:
    enum class Kind { Load, AddSource, RemoveSource, Checkpoint, Complete, Flush, Reset };

    struct Request {
        StateRequestId id = 0;
        Kind kind = Kind::Load;
        std::string text;
        ProgressUpdate progress;
        CompletionUpdate completion;
    };

    struct StoredResult {
        StateResult result;
        int64_t producedAtMs = 0;
    };

    StateRequestId submit(Request request);
    void run();
    StateResult execute(const Request& request);
    void executeLoad(StateResult& out);
    void executeAddSource(const std::string& uri, StateResult& out);
    void executeRemoveSource(const std::string& key, StateResult& out);
    void executeCheckpoint(const ProgressUpdate& update, StateResult& out);
    void executeCompletion(const CompletionUpdate& update, StateResult& out);
    void executeFlush(StateResult& out);
    void executeReset(StateResult& out);

    void persistLibrary(std::shared_ptr<LibraryStore> candidate, StateResult& out);
    void persistSources(std::shared_ptr<SourcesModel> candidate, StateResult& out);
    void reject(StateResult& out, StoreStatus status, std::string error) const;
    bool isStale(const std::string& id, uint64_t revision, int64_t storedUpdatedAtMs,
                 int64_t observedAtMs, StateResult& out) const;
    std::string validateIdentity(const std::string& id, const char* what) const;
    std::string blockedMessage(const char* store, StoreStatus status, const std::string& why) const;
    std::string libraryPath() const;
    std::string sourcesPath() const;
    StateResult refusedResult(StateRequestId id, std::string error) const;
    void trimLocked();

    const StateDirectory directory_;
    const std::function<int64_t()> nowMs_;
    const std::size_t maxRetainedResults_;

    // Worker thread only.
    std::shared_ptr<const LibraryStore> library_;
    std::shared_ptr<const SourcesModel> sources_;
    StoreStatus libraryStatus_ = StoreStatus::Absent;
    StoreStatus sourcesStatus_ = StoreStatus::Absent;
    bool libraryBlocked_ = false;
    bool sourcesBlocked_ = false;
    StoreStatus libraryBlockedStatus_ = StoreStatus::Absent;
    StoreStatus sourcesBlockedStatus_ = StoreStatus::Absent;
    std::string libraryBlockedError_;
    std::string sourcesBlockedError_;
    std::unordered_map<std::string, uint64_t> lastRevision_;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> pending_;
    std::deque<StoredResult> results_;
    bool shuttingDown_ = false;
    std::atomic<StateRequestId> nextRequestId_{1};
    std::thread thread_;
};

} // namespace media
