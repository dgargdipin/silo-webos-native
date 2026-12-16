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
// presentation time (< 0 means "not observed" and is rejected).
// `identityStrength` is what the evidence behind `id` is worth and is stored
// with the record: Verified or Uncertain, never Unknown (an identity that was
// not observed is no key at all).
struct ProgressUpdate {
    std::string id;
    std::string title;
    std::string sourceUri;
    std::string sourceId;
    IdentityStrength identityStrength = IdentityStrength::Unknown;
    int64_t positionNs = -1;
    int64_t durationNs = 0;
    uint64_t revision = 0;
    int64_t observedAtMs = 0; // recorded; never used to reject a newer revision, 0 = now
};

// Natural end of playback. Completion is an upsert, so a first play that ends
// before any checkpoint still records the item as watched, and it dominates an
// earlier checkpoint for the same id. Only a verified identity may retire a
// resume point: weak evidence cannot claim the viewer finished the film.
struct CompletionUpdate {
    std::string id;
    std::string title;
    std::string sourceUri;
    std::string sourceId;
    IdentityStrength identityStrength = IdentityStrength::Unknown;
    int64_t durationNs = 0;
    uint64_t revision = 0;
    int64_t completedAtMs = 0; // 0 = now
};

enum class StateOutcome {
    Applied,            // committed to the worker's state and to disk
    SessionOnly,        // committed in memory; nothing durable was written
    Ignored,            // stale ordering: the previous state was kept, nothing was written
    Rejected,           // invalid request or blocked store: nothing changed
    Failed,             // the write failed; the previous state and file were kept
    DurabilityUncertain, // the rename may have landed; its barrier failed. The
                         // committed state is what the store now holds (re-read),
                         // and that store refuses mutations until flush() verifies it
                         // or reset() discards it.
};

// Outcome of one request. `status` is the store status of the operation;
// `library`/`sources` are the committed state when the request finished, shared
// and immutable, and are null only when the request was never executed (backlog
// full or worker already shut down).
struct StateResult {
    StateRequestId id = 0;
    uint64_t revision = 0;
    StateOutcome outcome = StateOutcome::Rejected;
    StoreStatus status = StoreStatus::Ok;
    std::string error;
    std::shared_ptr<const LibraryStore> library;
    std::shared_ptr<const SourcesModel> sources;
};

// The store's answer to one admitted source mutation: what it did and the exact
// list it holds now. A DurabilityUncertain commit carries the re-read state, so
// a caller can never keep an older view than the file has.
struct SourceCommit {
    StateRequestId requestId = 0;
    SourceOutcome outcome = SourceOutcome::Rejected;
    std::string error;
    std::shared_ptr<const SourcesModel> sources;
};

// Serializes every library/sources mutation onto its own thread. Callers only
// enqueue a request and poll for bounded results; disk I/O never happens on the
// calling thread. One mutation is executed at a time, so two writers cannot
// interleave, and a result is only Applied when the mutation is both in the
// committed state and on disk.
// A worker loads its stores before it executes any request, so a mutation can
// never run against empty models and overwrite an existing store; requests
// submitted in the meantime queue behind that initialization.
class StateWorker {
public:
    // A bounded backlog: when full, a request is answered immediately instead
    // of blocking the frame thread.
    static constexpr std::size_t kMaxPendingRequests = 64;
    static constexpr std::size_t kMaxRetainedResults = 256;
    static constexpr int64_t kResultTtlMs = 60'000;

    static constexpr const char* kLibraryFile = "library.json";
    static constexpr const char* kPreferencesFile = "preferences.json";
    static constexpr const char* kSourcesFile = "sources.json";
    // Durable Ether direct-play pinned selectors (separate versioned sidecar).
    static constexpr const char* kPinsFile = "direct_play_pins.json";

    // `directory` comes from resolveStateDirectory(). durable == false means
    // session-only: nothing is read or written, every mutation still applies in
    // memory and reports SessionOnly. `nowMs` may be called from the worker and
    // from caller threads, so it must be thread-safe.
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
    // One proven track selection (or explicit subtitle Off), persisted in its
    // own versioned sidecar on the same bounded, atomic write path, with the
    // same durability outcomes. Never submitted for a pending, refused or
    // rolled-back choice. A corrupt sidecar blocks preference writes without
    // blocking links/progress.
    StateRequestId savePreference(TrackPreference preference);
    // Persists one exact-pinned direct-play selector in its own sidecar on the
    // same bounded atomic write path. Never carries URL/handle/token/grant_id.
    StateRequestId saveDirectPlayPin(DirectPlayPin pin);
    // Re-writes both stores from the committed state. This is the verification
    // step that clears a store left uncertain by a failed save; a store that
    // could not be loaded stays blocked until reset().
    StateRequestId flush();
    // Discards only the stores whose load failed or whose write left them
    // uncertain, so a corrupt store can be replaced by a later mutation and an
    // unverifiable one by an explicit decision; every other store is kept.
    StateRequestId reset();

    // Non-blocking. Results are expired by age and retained up to the
    // configured bound; the oldest are dropped first.
    std::optional<StateResult> poll();
    // The same retention for source mutations, one commit per request that
    // touched the source list (add, remove, load, reset). The frame thread
    // adopts them; an id it did not admit (another owner's load) is ignored.
    std::optional<SourceCommit> takeSourceCommit();
    // The committed source list as it stands, for a first paint before any
    // commit has landed.
    std::shared_ptr<const SourcesModel> sourcesSnapshot() const;
    // Processes everything already queued, then stops. Results stay pollable.
    void requestShutdown();
    // Bounded-shutdown observation: true once the worker thread has exited its
    // run loop. joinIfStopped() joins that already-finished thread and returns
    // false while the worker is still live (callers must not destroy the
    // object beneath a still-running worker).
    bool stopped() const { return exited_.load(); }
    bool joinIfStopped();

private:
    enum class Kind {
        Load,
        AddSource,
        RemoveSource,
        Checkpoint,
        Complete,
        Preference,
        Pin,
        Flush,
        Reset
    };

    struct Request {
        StateRequestId id = 0;
        Kind kind = Kind::Load;
        std::string text;
        ProgressUpdate progress;
        CompletionUpdate completion;
        TrackPreference preference;
        DirectPlayPin pin;
    };

    struct StoredResult {
        StateResult result;
        int64_t producedAtMs = 0;
    };

    StateRequestId submit(Request request);
    void run();
    void initialize();
    StateResult execute(const Request& request);
    void executeLoad(StateResult& out);
    void executeAddSource(const std::string& uri, StateResult& out);
    void executeRemoveSource(const std::string& key, StateResult& out);
    void executeCheckpoint(const ProgressUpdate& update, StateResult& out);
    void executeCompletion(const CompletionUpdate& update, StateResult& out);
    void executePreference(const TrackPreference& preference, StateResult& out);
    void executePin(const DirectPlayPin& pin, StateResult& out);
    void executeFlush(StateResult& out);
    void executeReset(StateResult& out);

    void persistLibrary(std::shared_ptr<LibraryStore> candidate, StateResult& out);
    void persistPreferences(std::shared_ptr<LibraryStore> candidate, StateResult& out);
    void persistPins(std::shared_ptr<LibraryStore> candidate, StateResult& out);
    void persistSources(std::shared_ptr<SourcesModel> candidate, StateResult& out);
    // Publishes the answer for a request that touched the source list.
    void publishSourceCommit(const StateResult& result);
    void reject(StateResult& out, StoreStatus status, std::string error) const;
    // True when the store cannot be mutated; `out` is already rejected.
    bool libraryUnavailable(StateResult& out) const;
    bool preferencesUnavailable(StateResult& out) const;
    bool pinsUnavailable(StateResult& out) const;
    bool sourcesUnavailable(StateResult& out) const;
    bool isStale(const std::string& id, uint64_t revision, StateResult& out) const;
    std::string validateIdentity(const std::string& id, const char* what) const;
    std::string blockedMessage(const char* store, StoreStatus status, const std::string& why,
                               const char* recovery) const;
    std::string libraryPath() const;
    std::string preferencesPath() const;
    std::string pinsPath() const;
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
    StoreStatus preferencesStatus_ = StoreStatus::Absent;
    StoreStatus pinsStatus_ = StoreStatus::Absent;
    StoreStatus sourcesStatus_ = StoreStatus::Absent;
    bool libraryBlocked_ = false;
    bool preferencesBlocked_ = false;
    bool pinsBlocked_ = false;
    bool sourcesBlocked_ = false;
    // A save failed without proving whether the rename landed: the attempted
    // state is committed and the store refuses mutations until flush().
    bool libraryUncertain_ = false;
    bool preferencesUncertain_ = false;
    bool pinsUncertain_ = false;
    bool sourcesUncertain_ = false;
    StoreStatus libraryBlockedStatus_ = StoreStatus::Absent;
    StoreStatus preferencesBlockedStatus_ = StoreStatus::Absent;
    StoreStatus pinsBlockedStatus_ = StoreStatus::Absent;
    StoreStatus sourcesBlockedStatus_ = StoreStatus::Absent;
    std::string libraryBlockedError_;
    std::string preferencesBlockedError_;
    std::string pinsBlockedError_;
    std::string sourcesBlockedError_;
    std::unordered_map<std::string, uint64_t> lastRevision_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> pending_;
    std::deque<StoredResult> results_;
    std::deque<SourceCommit> sourceCommits_;
    // The committed source list as the frame thread may read it.
    std::shared_ptr<const SourcesModel> sourcesCommitted_;
    bool shuttingDown_ = false;
    std::atomic<bool> exited_{false};
    std::atomic<StateRequestId> nextRequestId_{1};
    std::thread thread_;
};

} // namespace media
