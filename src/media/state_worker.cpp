#include "media/state_worker.hpp"

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

#include "media/redact.hpp"

namespace media {
namespace {

int64_t systemNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string joinErrors(const std::vector<std::string>& errors) {
    std::string out;
    for (const std::string& error : errors) {
        if (!out.empty()) out += "; ";
        out += error;
    }
    return out;
}

// LibraryStore::save() returns false for both "the write did not land" and
// "the rename landed but its directory fsync failed". Re-read the file to tell
// them apart: an unchanged document means it did not land, anything else (or a
// file we can no longer read) means durability is unproven.
StoreStatus classifyLibrarySaveFailure(const std::string& path, const LibraryStore& committed) {
    LibraryStore probe;
    std::string error;
    if (!probe.load(path, error)) return StoreStatus::DurabilityUncertain;
    if (probe.entries() == committed.entries()) return StoreStatus::WriteFailed;
    return StoreStatus::DurabilityUncertain;
}

StoreStatus classifySourcesSaveFailure(const std::string& path, const SourcesModel& committed) {
    SourcesModel probe;
    std::string error;
    if (!probe.load(path, error)) return StoreStatus::DurabilityUncertain;
    if (probe.sources() == committed.sources() && probe.selectedIndex() == committed.selectedIndex())
        return StoreStatus::WriteFailed;
    return StoreStatus::DurabilityUncertain;
}

StateOutcome outcomeForFailedWrite(StoreStatus status) {
    return status == StoreStatus::DurabilityUncertain ? StateOutcome::Uncertain
                                                      : StateOutcome::Failed;
}

} // namespace

StateWorker::StateWorker(StateDirectory directory, std::function<int64_t()> nowMs,
                         std::size_t maxRetainedResults)
    : directory_(std::move(directory)),
      nowMs_(nowMs ? std::move(nowMs) : std::function<int64_t()>(systemNowMs)),
      maxRetainedResults_(std::max<std::size_t>(1, maxRetainedResults)),
      library_(std::make_shared<LibraryStore>()),
      sources_(std::make_shared<SourcesModel>()),
      thread_([this] { run(); }) {}

StateWorker::~StateWorker() {
    requestShutdown();
    if (thread_.joinable()) thread_.join();
}

StateRequestId StateWorker::load() {
    Request request;
    request.kind = Kind::Load;
    return submit(std::move(request));
}

StateRequestId StateWorker::addSource(std::string uri) {
    Request request;
    request.kind = Kind::AddSource;
    request.text = std::move(uri);
    return submit(std::move(request));
}

StateRequestId StateWorker::removeSource(std::string sourceIdOrUri) {
    Request request;
    request.kind = Kind::RemoveSource;
    request.text = std::move(sourceIdOrUri);
    return submit(std::move(request));
}

StateRequestId StateWorker::checkpoint(ProgressUpdate update) {
    Request request;
    request.kind = Kind::Checkpoint;
    request.progress = std::move(update);
    return submit(std::move(request));
}

StateRequestId StateWorker::complete(CompletionUpdate update) {
    Request request;
    request.kind = Kind::Complete;
    request.completion = std::move(update);
    return submit(std::move(request));
}

StateRequestId StateWorker::flush() {
    Request request;
    request.kind = Kind::Flush;
    return submit(std::move(request));
}

StateRequestId StateWorker::reset() {
    Request request;
    request.kind = Kind::Reset;
    return submit(std::move(request));
}

std::optional<StateResult> StateWorker::poll() {
    std::lock_guard<std::mutex> lock(mutex_);
    trimLocked();
    if (results_.empty()) return std::nullopt;
    StateResult result = std::move(results_.front().result);
    results_.pop_front();
    return result;
}

void StateWorker::requestShutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shuttingDown_ = true;
    }
    cv_.notify_all();
}

StateRequestId StateWorker::submit(Request request) {
    request.id = nextRequestId_.fetch_add(1);
    const StateRequestId id = request.id;
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuttingDown_) {
        results_.push_back({refusedResult(id, "state worker is shutting down; request not queued"), nowMs_()});
    } else if (pending_.size() >= kMaxPendingRequests) {
        results_.push_back({refusedResult(id, "state worker backlog is full; request not queued"), nowMs_()});
    } else {
        pending_.push_back(std::move(request));
        cv_.notify_all();
    }
    trimLocked();
    return id;
}

void StateWorker::run() {
    // Load before the first request runs: a mutation queued during construction
    // must not run against empty models, which is what overwrites an existing
    // store. Requests submitted meanwhile simply stay queued behind this.
    initialize();
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        cv_.wait(lock, [this] { return !pending_.empty() || shuttingDown_; });
        if (pending_.empty()) return; // shutdown requested and everything drained
        Request request = std::move(pending_.front());
        pending_.pop_front();
        cv_.notify_all();
        lock.unlock();
        StateResult result = execute(request);
        lock.lock();
        results_.push_back({std::move(result), nowMs_()});
        trimLocked();
    }
}

void StateWorker::initialize() {
    StateResult out;
    // Failures block the affected store and stay visible through every later
    // result, so an initialization error is never lost; load() re-reports it.
    executeLoad(out);
}

StateResult StateWorker::execute(const Request& request) {
    StateResult out;
    out.id = request.id;
    out.durable = directory_.durable;
    switch (request.kind) {
        case Kind::Load:
            executeLoad(out);
            break;
        case Kind::AddSource:
            executeAddSource(request.text, out);
            break;
        case Kind::RemoveSource:
            executeRemoveSource(request.text, out);
            break;
        case Kind::Checkpoint:
            out.revision = request.progress.revision;
            executeCheckpoint(request.progress, out);
            break;
        case Kind::Complete:
            out.revision = request.completion.revision;
            executeCompletion(request.completion, out);
            break;
        case Kind::Flush:
            executeFlush(out);
            break;
        case Kind::Reset:
            executeReset(out);
            break;
    }
    out.library = library_;
    out.sources = sources_;
    return out;
}

void StateWorker::executeLoad(StateResult& out) {
    if (!directory_.durable) {
        // Session-only: no store exists to read, and every result says so.
        library_ = std::make_shared<LibraryStore>();
        sources_ = std::make_shared<SourcesModel>();
        libraryStatus_ = StoreStatus::Absent;
        sourcesStatus_ = StoreStatus::Absent;
        libraryBlocked_ = sourcesBlocked_ = false;
        libraryUncertain_ = sourcesUncertain_ = false;
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Absent;
        out.error = directory_.error.empty() ? "session-only: no verified state directory"
                                             : directory_.error;
        return;
    }

    std::vector<std::string> errors;
    auto library = std::make_shared<LibraryStore>();
    std::string why;
    if (library->load(libraryPath(), why)) {
        library_ = std::move(library);
        libraryStatus_ = library_->status();
        libraryBlocked_ = false;
        libraryUncertain_ = false;
        libraryBlockedError_.clear();
    } else {
        libraryBlocked_ = true;
        libraryBlockedStatus_ = library->status();
        libraryBlockedError_ = why;
        errors.push_back(why);
    }

    auto sources = std::make_shared<SourcesModel>();
    why.clear();
    if (sources->load(sourcesPath(), why)) {
        sources_ = std::move(sources);
        sourcesStatus_ = sources_->status();
        sourcesBlocked_ = false;
        sourcesUncertain_ = false;
        sourcesBlockedError_.clear();
    } else {
        sourcesBlocked_ = true;
        sourcesBlockedStatus_ = sources->status();
        sourcesBlockedError_ = why;
        errors.push_back(why);
    }

    if (!errors.empty()) {
        out.outcome = StateOutcome::Failed;
        out.status = libraryBlocked_ ? libraryBlockedStatus_ : sourcesBlockedStatus_;
        out.error = joinErrors(errors);
        return;
    }
    out.outcome = StateOutcome::Applied;
    out.status = libraryStatus_ == StoreStatus::Ok || sourcesStatus_ == StoreStatus::Ok
                     ? StoreStatus::Ok
                     : StoreStatus::Absent;
}

void StateWorker::executeAddSource(const std::string& uri, StateResult& out) {
    if (sourcesUnavailable(out)) return;
    auto candidate = std::make_shared<SourcesModel>(*sources_);
    std::string why;
    if (!candidate->add(uri, why)) {
        reject(out, StoreStatus::Ok, redactText(why));
        return;
    }
    persistSources(std::move(candidate), out);
}

void StateWorker::executeRemoveSource(const std::string& key, StateResult& out) {
    if (sourcesUnavailable(out)) return;
    auto candidate = std::make_shared<SourcesModel>(*sources_);
    std::string matchedUri;
    for (const MediaSource& source : candidate->sources()) {
        if (source.uri == key ||
            (!key.empty() && (source.versionId == key || source.resourceIdentity == key))) {
            matchedUri = source.uri;
            break;
        }
    }
    if (matchedUri.empty() || !candidate->remove(matchedUri)) {
        reject(out, StoreStatus::Ok, "no such source: " + redactText(key));
        return;
    }
    persistSources(std::move(candidate), out);
}

void StateWorker::executeCheckpoint(const ProgressUpdate& update, StateResult& out) {
    if (const std::string invalid = validateIdentity(update.id, "checkpoint"); !invalid.empty()) {
        reject(out, StoreStatus::Ok, invalid);
        return;
    }
    if (update.positionNs < 0) {
        reject(out, StoreStatus::Ok, "checkpoint rejected: position was not observed");
        return;
    }
    if (libraryUnavailable(out)) return;
    const int64_t atMs = update.observedAtMs > 0 ? update.observedAtMs : nowMs_();
    if (isStale(update.id, update.revision, out)) return;

    auto candidate = std::make_shared<LibraryStore>(*library_);
    candidate->recordProgress(update.id, update.title, update.sourceUri, update.positionNs,
                              update.durationNs, atMs);
    persistLibrary(std::move(candidate), out);
    if (out.outcome == StateOutcome::Applied || out.outcome == StateOutcome::Uncertain)
        lastRevision_[update.id] = update.revision;
}

void StateWorker::executeCompletion(const CompletionUpdate& update, StateResult& out) {
    if (const std::string invalid = validateIdentity(update.id, "completion"); !invalid.empty()) {
        reject(out, StoreStatus::Ok, invalid);
        return;
    }
    if (libraryUnavailable(out)) return;
    const int64_t atMs = update.completedAtMs > 0 ? update.completedAtMs : nowMs_();
    if (isStale(update.id, update.revision, out)) return;

    auto candidate = std::make_shared<LibraryStore>(*library_);
    candidate->recordCompletion(update.id, update.title, update.sourceUri, update.durationNs, atMs);
    persistLibrary(std::move(candidate), out);
    if (out.outcome == StateOutcome::Applied || out.outcome == StateOutcome::Uncertain)
        lastRevision_[update.id] = update.revision;
}

void StateWorker::executeFlush(StateResult& out) {
    if (libraryBlocked_ || sourcesBlocked_) {
        const bool library = libraryBlocked_;
        reject(out, library ? libraryBlockedStatus_ : sourcesBlockedStatus_,
               library ? blockedMessage("library", libraryBlockedStatus_, libraryBlockedError_,
                                        "reset it")
                       : blockedMessage("sources", sourcesBlockedStatus_, sourcesBlockedError_,
                                        "reset it"));
        return;
    }
    if (!directory_.durable) {
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }

    // Re-save the committed state. This is also the verification step that
    // clears a store an earlier failed save left uncertain.
    persistLibrary(std::make_shared<LibraryStore>(*library_), out);
    if (out.outcome != StateOutcome::Applied) return;
    persistSources(std::make_shared<SourcesModel>(*sources_), out);
}

void StateWorker::executeReset(StateResult& out) {
    bool cleared = false;
    if (libraryBlocked_ || libraryUncertain_) {
        library_ = std::make_shared<LibraryStore>();
        libraryStatus_ = StoreStatus::Absent;
        libraryBlocked_ = false;
        libraryUncertain_ = false;
        libraryBlockedStatus_ = StoreStatus::Absent;
        libraryBlockedError_.clear();
        cleared = true;
    }
    if (sourcesBlocked_ || sourcesUncertain_) {
        sources_ = std::make_shared<SourcesModel>();
        sourcesStatus_ = StoreStatus::Absent;
        sourcesBlocked_ = false;
        sourcesUncertain_ = false;
        sourcesBlockedStatus_ = StoreStatus::Absent;
        sourcesBlockedError_.clear();
        cleared = true;
    }
    if (!cleared) {
        out.outcome = StateOutcome::Ignored;
        out.status = StoreStatus::Ok;
        out.error = "no store needed a reset";
        return;
    }
    out.outcome = StateOutcome::Applied;
    out.status = StoreStatus::Ok;
}

void StateWorker::persistLibrary(std::shared_ptr<LibraryStore> candidate, StateResult& out) {
    if (!directory_.durable) {
        library_ = std::move(candidate);
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    std::string error;
    if (candidate->save(libraryPath(), error)) {
        libraryStatus_ = candidate->status();
        library_ = std::move(candidate);
        libraryUncertain_ = false;
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    out.status = classifyLibrarySaveFailure(libraryPath(), *library_);
    out.outcome = outcomeForFailedWrite(out.status);
    out.error = error;
    if (out.outcome == StateOutcome::Uncertain) {
        // The rename may have landed. Serving the old model here would let the
        // next mutation overwrite state that is already on disk, so the
        // attempted state becomes the committed state and the store refuses
        // mutations until flush() verifies it.
        library_ = std::move(candidate);
        libraryUncertain_ = true;
        libraryBlockedError_ = out.error;
    }
}

void StateWorker::persistSources(std::shared_ptr<SourcesModel> candidate, StateResult& out) {
    if (!directory_.durable) {
        sources_ = std::move(candidate);
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    std::string error;
    if (candidate->save(sourcesPath(), error)) {
        sourcesStatus_ = candidate->status();
        sources_ = std::move(candidate);
        sourcesUncertain_ = false;
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    out.status = classifySourcesSaveFailure(sourcesPath(), *sources_);
    out.outcome = outcomeForFailedWrite(out.status);
    out.error = error;
    if (out.outcome == StateOutcome::Uncertain) {
        sources_ = std::move(candidate);
        sourcesUncertain_ = true;
        sourcesBlockedError_ = out.error;
    }
}

void StateWorker::reject(StateResult& out, StoreStatus status, std::string error) const {
    out.outcome = StateOutcome::Rejected;
    out.status = status;
    out.error = std::move(error);
}

bool StateWorker::libraryUnavailable(StateResult& out) const {
    if (libraryBlocked_) {
        reject(out, libraryBlockedStatus_,
               blockedMessage("library", libraryBlockedStatus_, libraryBlockedError_, "reset it"));
        return true;
    }
    if (libraryUncertain_) {
        reject(out, StoreStatus::DurabilityUncertain,
               blockedMessage("library", StoreStatus::DurabilityUncertain, libraryBlockedError_,
                              "flush or reset it"));
        return true;
    }
    return false;
}

bool StateWorker::sourcesUnavailable(StateResult& out) const {
    if (sourcesBlocked_) {
        reject(out, sourcesBlockedStatus_,
               blockedMessage("sources", sourcesBlockedStatus_, sourcesBlockedError_, "reset it"));
        return true;
    }
    if (sourcesUncertain_) {
        reject(out, StoreStatus::DurabilityUncertain,
               blockedMessage("sources", StoreStatus::DurabilityUncertain, sourcesBlockedError_,
                              "flush or reset it"));
        return true;
    }
    return false;
}

bool StateWorker::isStale(const std::string& id, uint64_t revision, StateResult& out) const {
    // Revision is the only ordering authority: a wall clock that moved
    // backwards must not discard a newer update.
    const auto known = lastRevision_.find(id);
    if (known == lastRevision_.end() || revision > known->second) return false;
    out.outcome = StateOutcome::Ignored;
    out.status = StoreStatus::Ok;
    out.error = "ignored stale update: revision " + std::to_string(revision) +
                " is not newer than " + std::to_string(known->second);
    return true;
}

std::string StateWorker::validateIdentity(const std::string& id, const char* what) const {
    if (id.empty()) return std::string(what) + " rejected: empty media identity";
    if (id.find("://") != std::string::npos)
        return std::string(what) + " rejected: media identity must not be a URL";
    return {};
}

std::string StateWorker::blockedMessage(const char* store, StoreStatus status,
                                        const std::string& why, const char* recovery) const {
    return std::string("refusing to mutate the ") + store + " store (" +
           storeStatusName(status) + "): " + why + " (" + recovery + " first)";
}

std::string StateWorker::libraryPath() const {
    return directory_.path + "/" + kLibraryFile;
}

std::string StateWorker::sourcesPath() const {
    return directory_.path + "/" + kSourcesFile;
}

StateResult StateWorker::refusedResult(StateRequestId id, std::string error) const {
    StateResult out;
    out.id = id;
    out.outcome = StateOutcome::Rejected;
    out.status = StoreStatus::Ok;
    out.durable = directory_.durable;
    out.error = std::move(error);
    return out;
}

void StateWorker::trimLocked() {
    const int64_t now = nowMs_();
    while (!results_.empty() && now - results_.front().producedAtMs >= kResultTtlMs)
        results_.pop_front();
    while (results_.size() > maxRetainedResults_)
        results_.pop_front();
}

} // namespace media
