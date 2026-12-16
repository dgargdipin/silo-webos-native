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

// Why a session-only result is not durable, in one spelling for every caller.
constexpr const char* kSessionOnlyReason = "session only: nothing durable was written";

std::string joinErrors(const std::vector<std::string>& errors) {
    std::string out;
    for (const std::string& error : errors) {
        if (!out.empty()) out += "; ";
        out += error;
    }
    return out;
}

// A failed save is not one fact: the write may have changed nothing, or the
// rename may have landed and only its directory barrier failed. Re-read the
// destination and let the file say what it holds. `committed` is the state the
// caller must adopt: the file's contents when it can be read, the attempted
// state when the file itself cannot be read (the rename most likely landed and
// nothing better is knowable).
template <typename Store>
struct SaveFailure {
    StoreStatus status = StoreStatus::WriteFailed;
    Store committed; // the state the store holds now
};

SaveFailure<LibraryStore> classifyLibrarySaveFailure(const std::string& path,
                                                    const LibraryStore& previous,
                                                    const LibraryStore& attempted) {
    SaveFailure<LibraryStore> out;
    LibraryStore probe;
    std::string error;
    if (!probe.load(path, error)) {
        // Unreadable or absent after a failed save: keep the attempted state,
        // which is the one the rename would have published.
        out.status = StoreStatus::DurabilityUncertain;
        out.committed = attempted;
        return out;
    }
    out.committed = probe;
    if (probe.entries() == previous.entries()) {
        out.status = StoreStatus::WriteFailed; // nothing landed
        return out;
    }
    out.status = StoreStatus::DurabilityUncertain;
    return out;
}

struct PreferencesSaveFailure {
    StoreStatus status = StoreStatus::WriteFailed;
    bool committedKnown = false;
    std::vector<TrackPreference> committedPreferences;
};

struct PinsSaveFailure {
    StoreStatus status = StoreStatus::WriteFailed;
    bool committedKnown = false;
    std::vector<DirectPlayPin> committedPins;
};

PreferencesSaveFailure classifyPreferencesSaveFailure(const std::string& path,
                                                      const LibraryStore& previous) {
    PreferencesSaveFailure out;
    LibraryStore probe;
    std::string error;
    if (!probe.loadPreferences(path, error)) {
        // Unreadable after a failed save: the rename may have landed, so keep
        // the attempted state in memory and block further preference writes.
        out.status = StoreStatus::DurabilityUncertain;
        return out;
    }
    out.committedPreferences = probe.preferences();
    if (probe.preferences() == previous.preferences()) {
        out.status = StoreStatus::WriteFailed; // nothing landed
        return out;
    }
    out.committedKnown = true;
    out.status = StoreStatus::DurabilityUncertain;
    return out;
}

PinsSaveFailure classifyPinsSaveFailure(const std::string& path,
                                       const LibraryStore& previous) {
    PinsSaveFailure out;
    LibraryStore probe;
    std::string error;
    if (!probe.loadPins(path, error)) {
        out.status = StoreStatus::DurabilityUncertain;
        return out;
    }
    out.committedPins = probe.pins();
    if (probe.pins() == previous.pins()) {
        out.status = StoreStatus::WriteFailed;
        return out;
    }
    out.committedKnown = true;
    out.status = StoreStatus::DurabilityUncertain;
    return out;
}

SaveFailure<SourcesModel> classifySourcesSaveFailure(const std::string& path,
                                                    const SourcesModel& previous,
                                                    const SourcesModel& attempted) {
    SaveFailure<SourcesModel> out;
    SourcesModel probe;
    std::string error;
    if (!probe.load(path, error)) {
        out.status = StoreStatus::DurabilityUncertain;
        out.committed = attempted;
        return out;
    }
    out.committed = probe;
    if (probe.sources() == previous.sources() && probe.selectedIndex() == previous.selectedIndex()) {
        out.status = StoreStatus::WriteFailed; // nothing landed
        return out;
    }
    out.status = StoreStatus::DurabilityUncertain;
    return out;
}

StateOutcome outcomeForFailedWrite(StoreStatus status) {
    return status == StoreStatus::DurabilityUncertain ? StateOutcome::DurabilityUncertain
                                                      : StateOutcome::Failed;
}

// What the store's own outcome means to a caller of a source mutation.
SourceOutcome sourceOutcomeFor(StateOutcome outcome) {
    switch (outcome) {
        case StateOutcome::Applied: return SourceOutcome::Applied;
        case StateOutcome::SessionOnly: return SourceOutcome::SessionOnly;
        case StateOutcome::DurabilityUncertain: return SourceOutcome::DurabilityUncertain;
        default: return SourceOutcome::Rejected;
    }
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

StateRequestId StateWorker::savePreference(TrackPreference preference) {
    Request request;
    request.kind = Kind::Preference;
    request.preference = std::move(preference);
    return submit(std::move(request));
}

StateRequestId StateWorker::saveDirectPlayPin(DirectPlayPin pin) {
    Request request;
    request.kind = Kind::Pin;
    request.pin = std::move(pin);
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

std::optional<SourceCommit> StateWorker::takeSourceCommit() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sourceCommits_.empty()) return std::nullopt;
    SourceCommit commit = std::move(sourceCommits_.front());
    sourceCommits_.pop_front();
    return commit;
}

std::shared_ptr<const SourcesModel> StateWorker::sourcesSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sourcesCommitted_;
}

void StateWorker::requestShutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shuttingDown_ = true;
    }
    cv_.notify_all();
}

bool StateWorker::joinIfStopped() {
    if (!exited_.load()) return false;
    if (thread_.joinable()) thread_.join();
    return true;
}

StateRequestId StateWorker::submit(Request request) {
    request.id = nextRequestId_.fetch_add(1);
    const StateRequestId id = request.id;
    const Kind kind = request.kind;
    std::lock_guard<std::mutex> lock(mutex_);
    const char* refusal = nullptr;
    if (shuttingDown_)
        refusal = "state worker is shutting down; request not queued";
    else if (pending_.size() >= kMaxPendingRequests)
        refusal = "state worker backlog is full; request not queued";
    if (refusal != nullptr) {
        results_.push_back({refusedResult(id, refusal), nowMs_()});
        // A source request owes its caller a commit as well: a runtime waiting
        // for that answer would otherwise never finish its command.
        if (kind == Kind::AddSource || kind == Kind::RemoveSource || kind == Kind::Load ||
            kind == Kind::Reset)
            sourceCommits_.push_back(
                SourceCommit{id, SourceOutcome::Rejected, refusal, sourcesCommitted_});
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
        if (pending_.empty()) {
            exited_.store(true);
            return; // shutdown requested and everything drained
        }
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
        case Kind::Preference:
            executePreference(request.preference, out);
            break;
        case Kind::Pin:
            executePin(request.pin, out);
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
    // One commit per request that touched the source list, including a refused
    // one: a caller that admitted a mutation always gets an answer.
    switch (request.kind) {
        case Kind::AddSource:
        case Kind::RemoveSource:
        case Kind::Load:
        case Kind::Reset:
            publishSourceCommit(out);
            break;
        default:
            break;
    }
    return out;
}

void StateWorker::executeLoad(StateResult& out) {
    if (!directory_.durable) {
        // Session-only: no store exists to read, and every result says so.
        library_ = std::make_shared<LibraryStore>();
        sources_ = std::make_shared<SourcesModel>();
        libraryStatus_ = StoreStatus::Absent;
        preferencesStatus_ = StoreStatus::Absent;
        pinsStatus_ = StoreStatus::Absent;
        sourcesStatus_ = StoreStatus::Absent;
        libraryBlocked_ = preferencesBlocked_ = pinsBlocked_ = sourcesBlocked_ = false;
        libraryUncertain_ = preferencesUncertain_ = pinsUncertain_ = sourcesUncertain_ = false;
        out.outcome = StateOutcome::SessionOnly;
        out.status = StoreStatus::Absent;
        out.error = directory_.error.empty() ? "session-only: no verified state directory"
                                             : directory_.error;
        return;
    }

    std::vector<std::string> errors;
    auto library = std::make_shared<LibraryStore>();
    std::string why;
    if (library->load(libraryPath(), why)) {
        libraryStatus_ = library->status();
        libraryBlocked_ = false;
        libraryUncertain_ = false;
        libraryBlockedError_.clear();
    } else {
        libraryBlocked_ = true;
        libraryBlockedStatus_ = library->status();
        libraryBlockedError_ = why;
        errors.push_back(why);
    }
    // Preferences are their own versioned sidecar. A corrupt sidecar blocks
    // only preference writes; links/progress remain usable. When the sidecar
    // is absent, embedded legacy preferences migrate once, idempotently.
    std::string preferenceWhy;
    if (library->loadPreferences(preferencesPath(), preferenceWhy)) {
        preferencesStatus_ = library->preferencesStatus();
        preferencesBlocked_ = false;
        preferencesUncertain_ = false;
        preferencesBlockedError_.clear();
        if (preferencesStatus_ == StoreStatus::Absent && !library->preferences().empty()) {
            std::string migrationError;
            if (library->savePreferences(preferencesPath(), migrationError)) {
                preferencesStatus_ = StoreStatus::Ok;
            } else {
                preferencesStatus_ = library->preferencesStatus();
                preferencesBlocked_ = true;
                preferencesBlockedStatus_ = preferencesStatus_;
                preferencesBlockedError_ = migrationError;
                errors.push_back(migrationError);
            }
        }
    } else {
        preferencesStatus_ = library->preferencesStatus();
        preferencesBlocked_ = true;
        preferencesUncertain_ = false;
        preferencesBlockedStatus_ = preferencesStatus_;
        preferencesBlockedError_ = preferenceWhy;
        errors.push_back(preferenceWhy);
    }
    // Direct-play pinned selectors are their own versioned sidecar. A corrupt
    // sidecar blocks only pin writes; links/progress/preferences stay usable.
    std::string pinsWhy;
    if (library->loadPins(pinsPath(), pinsWhy)) {
        pinsStatus_ = library->pinsStatus();
        pinsBlocked_ = false;
        pinsUncertain_ = false;
        pinsBlockedError_.clear();
    } else {
        pinsStatus_ = library->pinsStatus();
        pinsBlocked_ = true;
        pinsUncertain_ = false;
        pinsBlockedStatus_ = pinsStatus_;
        pinsBlockedError_ = pinsWhy;
        errors.push_back(pinsWhy);
    }
    library_ = std::move(library);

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
        out.status = libraryBlocked_         ? libraryBlockedStatus_
                     : preferencesBlocked_   ? preferencesBlockedStatus_
                     : pinsBlocked_          ? pinsBlockedStatus_
                                             : sourcesBlockedStatus_;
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
    // Prefer the opaque stable source id, then the exact saved URI, then legacy
    // version/resource aliases. An index is never a target; a missing id is
    // refused rather than deleting whichever source occupies a row now.
    const MediaSource* matched = nullptr;
    if (!key.empty()) {
        for (const MediaSource& source : candidate->sources()) {
            const std::string id = source.sourceId.empty() ? sourceIdFor(source.uri)
                                                           : source.sourceId;
            if (id == key) {
                matched = &source;
                break;
            }
        }
    }
    if (matched == nullptr) {
        for (const MediaSource& source : candidate->sources()) {
            if (source.uri == SourceResolver::normalizeScheme(key)) {
                matched = &source;
                break;
            }
        }
    }
    if (matched == nullptr && !key.empty()) {
        for (const MediaSource& source : candidate->sources()) {
            if (source.versionId == key || source.resourceIdentity == key) {
                matched = &source;
                break;
            }
        }
    }
    const std::string matchedId =
        matched != nullptr
            ? (matched->sourceId.empty() ? sourceIdFor(matched->uri) : matched->sourceId)
            : std::string();
    if (matched == nullptr || !candidate->removeById(matchedId)) {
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
    if (update.identityStrength == IdentityStrength::Unknown) {
        reject(out, StoreStatus::Ok, "checkpoint rejected: identity strength was not observed");
        return;
    }
    if (libraryUnavailable(out)) return;
    const int64_t atMs = update.observedAtMs > 0 ? update.observedAtMs : nowMs_();
    if (isStale(update.id, update.revision, out)) return;

    auto candidate = std::make_shared<LibraryStore>(*library_);
    candidate->recordProgress(update.id, update.title, update.sourceUri, update.identityStrength,
                              update.positionNs, update.durationNs, atMs, update.sourceId);
    persistLibrary(std::move(candidate), out);
    if (out.outcome == StateOutcome::Applied ||
        out.outcome == StateOutcome::DurabilityUncertain)
        lastRevision_[update.id] = update.revision;
}

void StateWorker::executeCompletion(const CompletionUpdate& update, StateResult& out) {
    if (const std::string invalid = validateIdentity(update.id, "completion"); !invalid.empty()) {
        reject(out, StoreStatus::Ok, invalid);
        return;
    }
    // Retiring a resume point is a claim about the resource as much as about the
    // viewer: only a verified identity may make it, so weak evidence never
    // turns an uncertain attempt into a finished film.
    if (update.identityStrength != IdentityStrength::Verified) {
        reject(out, StoreStatus::Ok,
               "completion rejected: an unverified identity cannot retire a resume point");
        return;
    }
    if (libraryUnavailable(out)) return;
    const int64_t atMs = update.completedAtMs > 0 ? update.completedAtMs : nowMs_();
    if (isStale(update.id, update.revision, out)) return;

    auto candidate = std::make_shared<LibraryStore>(*library_);
    candidate->recordCompletion(update.id, update.title, update.sourceUri, update.durationNs, atMs,
                                update.sourceId);
    persistLibrary(std::move(candidate), out);
    if (out.outcome == StateOutcome::Applied ||
        out.outcome == StateOutcome::DurabilityUncertain)
        lastRevision_[update.id] = update.revision;
}

void StateWorker::executePreference(const TrackPreference& preference, StateResult& out) {
    if (const std::string invalid = validateIdentity(preference.mediaId, "preference");
        !invalid.empty()) {
        reject(out, StoreStatus::Ok, invalid);
        return;
    }
    if (preference.profileScope.empty()) {
        reject(out, StoreStatus::Ok, "preference rejected: empty profile scope");
        return;
    }
    if (preference.sourceId.empty()) {
        reject(out, StoreStatus::Ok, "preference rejected: empty source id");
        return;
    }
    if (preference.identityStrength == IdentityStrength::Unknown) {
        reject(out, StoreStatus::Ok,
               "preference rejected: identity strength was not observed");
        return;
    }
    if (preference.explicitOff && preference.kind != TrackKind::Subtitle) {
        reject(out, StoreStatus::Ok, "preference rejected: explicit Off is only for subtitles");
        return;
    }
    if (!preference.explicitOff && preference.stableTrackId.empty() &&
        preference.language.empty() && preference.codec.empty()) {
        reject(out, StoreStatus::Ok,
               "preference rejected: no track identity or fingerprint");
        return;
    }
    if (preferencesUnavailable(out)) return;
    auto candidate = std::make_shared<LibraryStore>(*library_);
    std::string why;
    if (!candidate->recordPreference(preference)) {
        reject(out, StoreStatus::Ok, "preference rejected");
        return;
    }
    persistPreferences(std::move(candidate), out);
}

void StateWorker::executePin(const DirectPlayPin& pin, StateResult& out) {
    if (pin.itemId.empty() || pin.scopeKey.empty() || pin.editionId.empty() ||
        pin.representationId.empty()) {
        reject(out, StoreStatus::Ok, "direct-play pin rejected: incomplete selector");
        return;
    }
    if (pinsUnavailable(out)) return;
    auto candidate = std::make_shared<LibraryStore>(*library_);
    if (!candidate->recordPin(pin)) {
        reject(out, StoreStatus::Ok, "direct-play pin rejected: invalid selector");
        return;
    }
    persistPins(std::move(candidate), out);
}

void StateWorker::executeFlush(StateResult& out) {
    if (libraryBlocked_ || preferencesBlocked_ || pinsBlocked_ || sourcesBlocked_) {
        const char* store = libraryBlocked_ ? "library"
                            : preferencesBlocked_ ? "preferences"
                            : pinsBlocked_ ? "direct-play pins"
                                                   : "sources";
        const StoreStatus status = libraryBlocked_ ? libraryBlockedStatus_
                                   : preferencesBlocked_ ? preferencesBlockedStatus_
                                   : pinsBlocked_ ? pinsBlockedStatus_
                                                         : sourcesBlockedStatus_;
        const std::string& why = libraryBlocked_ ? libraryBlockedError_
                                 : preferencesBlocked_ ? preferencesBlockedError_
                                 : pinsBlocked_ ? pinsBlockedError_
                                                       : sourcesBlockedError_;
        reject(out, status, blockedMessage(store, status, why, "reset it"));
        return;
    }
    if (!directory_.durable) {
        out.outcome = StateOutcome::SessionOnly;
        out.status = StoreStatus::Ok;
        return;
    }

    // Re-save the committed state. This is also the verification step that
    // clears a store an earlier failed save left uncertain.
    persistLibrary(std::make_shared<LibraryStore>(*library_), out);
    if (out.outcome != StateOutcome::Applied) return;
    if (preferencesUncertain_ || preferencesStatus_ != StoreStatus::Absent) {
        persistPreferences(std::make_shared<LibraryStore>(*library_), out);
        if (out.outcome != StateOutcome::Applied) return;
    }
    if (pinsUncertain_ || pinsStatus_ != StoreStatus::Absent) {
        persistPins(std::make_shared<LibraryStore>(*library_), out);
        if (out.outcome != StateOutcome::Applied) return;
    }
    persistSources(std::make_shared<SourcesModel>(*sources_), out);
}

void StateWorker::executeReset(StateResult& out) {
    bool cleared = false;
    if (libraryBlocked_ || libraryUncertain_) {
        auto reset = std::make_shared<LibraryStore>(*library_);
        reset->resetEntries();
        library_ = std::move(reset);
        libraryStatus_ = StoreStatus::Absent;
        libraryBlocked_ = false;
        libraryUncertain_ = false;
        libraryBlockedStatus_ = StoreStatus::Absent;
        libraryBlockedError_.clear();
        cleared = true;
    }
    if (preferencesBlocked_ || preferencesUncertain_) {
        auto reset = std::make_shared<LibraryStore>(*library_);
        reset->resetPreferences();
        library_ = std::move(reset);
        preferencesStatus_ = StoreStatus::Absent;
        preferencesBlocked_ = false;
        preferencesUncertain_ = false;
        preferencesBlockedStatus_ = StoreStatus::Absent;
        preferencesBlockedError_.clear();
        cleared = true;
    }
    if (pinsBlocked_ || pinsUncertain_) {
        auto reset = std::make_shared<LibraryStore>(*library_);
        reset->resetPins();
        library_ = std::move(reset);
        pinsStatus_ = StoreStatus::Absent;
        pinsBlocked_ = false;
        pinsUncertain_ = false;
        pinsBlockedStatus_ = StoreStatus::Absent;
        pinsBlockedError_.clear();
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
    out.outcome = directory_.durable ? StateOutcome::Applied : StateOutcome::SessionOnly;
    out.status = StoreStatus::Ok;
}

void StateWorker::persistLibrary(std::shared_ptr<LibraryStore> candidate, StateResult& out) {
    if (!directory_.durable) {
        library_ = std::move(candidate);
        out.outcome = StateOutcome::SessionOnly;
        out.status = StoreStatus::Ok;
        out.error = kSessionOnlyReason;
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
    // Nothing is claimed about durability here: re-read the destination and let
    // it decide which state the store holds now.
    const SaveFailure<LibraryStore> failure =
        classifyLibrarySaveFailure(libraryPath(), *library_, *candidate);
    out.status = failure.status;
    out.outcome = outcomeForFailedWrite(out.status);
    out.error = error;
    if (out.outcome == StateOutcome::DurabilityUncertain) {
        // The rename may have landed. Adopting the file's own entries is what
        // keeps the next mutation from overwriting a change that is already
        // on disk; preferences stay with their independent sidecar.
        auto adopted = std::make_shared<LibraryStore>(failure.committed);
        adopted->replacePreferences(library_->preferences());
        adopted->replacePins(library_->pins());
        library_ = std::move(adopted);
        libraryUncertain_ = true;
        libraryBlockedError_ = out.error;
    }
}

void StateWorker::persistPreferences(std::shared_ptr<LibraryStore> candidate, StateResult& out) {
    if (!directory_.durable) {
        library_ = std::move(candidate);
        out.outcome = StateOutcome::SessionOnly;
        out.status = StoreStatus::Ok;
        out.error = kSessionOnlyReason;
        return;
    }
    std::string error;
    if (candidate->savePreferences(preferencesPath(), error)) {
        preferencesStatus_ = candidate->preferencesStatus();
        library_ = std::move(candidate);
        preferencesUncertain_ = false;
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    const PreferencesSaveFailure failure =
        classifyPreferencesSaveFailure(preferencesPath(), *library_);
    out.status = failure.status;
    out.outcome = outcomeForFailedWrite(out.status);
    out.error = error;
    if (out.outcome == StateOutcome::DurabilityUncertain) {
        // Adopt the sidecar's own preference list while keeping the committed
        // library entries untouched; the store blocks preference mutations
        // until flush() verifies it. If the sidecar cannot be read back, the
        // attempted state is what the rename most likely published.
        if (failure.committedKnown) {
            auto adopted = std::make_shared<LibraryStore>(*library_);
            adopted->replacePreferences(failure.committedPreferences);
            library_ = std::move(adopted);
        } else {
            library_ = std::move(candidate);
        }
        preferencesUncertain_ = true;
        preferencesBlockedError_ = out.error;
    }
}

void StateWorker::persistPins(std::shared_ptr<LibraryStore> candidate, StateResult& out) {
    if (!directory_.durable) {
        library_ = std::move(candidate);
        out.outcome = StateOutcome::SessionOnly;
        out.status = StoreStatus::Ok;
        out.error = kSessionOnlyReason;
        return;
    }
    std::string error;
    if (candidate->savePins(pinsPath(), error)) {
        pinsStatus_ = candidate->pinsStatus();
        library_ = std::move(candidate);
        pinsUncertain_ = false;
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    const PinsSaveFailure failure = classifyPinsSaveFailure(pinsPath(), *library_);
    out.status = failure.status;
    out.outcome = outcomeForFailedWrite(out.status);
    out.error = error;
    if (out.outcome == StateOutcome::DurabilityUncertain) {
        if (failure.committedKnown) {
            auto adopted = std::make_shared<LibraryStore>(*library_);
            adopted->replacePins(failure.committedPins);
            library_ = std::move(adopted);
        } else {
            library_ = std::move(candidate);
        }
        pinsUncertain_ = true;
        pinsBlockedError_ = out.error;
    }
}

void StateWorker::persistSources(std::shared_ptr<SourcesModel> candidate, StateResult& out) {
    if (!directory_.durable) {
        sources_ = std::move(candidate);
        out.outcome = StateOutcome::SessionOnly;
        out.status = StoreStatus::Ok;
        out.error = kSessionOnlyReason;
        return;
    }
    const StoreWrite write = candidate->save(sourcesPath());
    if (write.status == StoreStatus::Ok) {
        sourcesStatus_ = candidate->status();
        sources_ = std::move(candidate);
        sourcesUncertain_ = false;
        out.outcome = StateOutcome::Applied;
        out.status = StoreStatus::Ok;
        return;
    }
    const SaveFailure<SourcesModel> failure =
        classifySourcesSaveFailure(sourcesPath(), *sources_, *candidate);
    out.status = failure.status;
    out.outcome = outcomeForFailedWrite(out.status);
    out.error = write.error;
    if (out.outcome == StateOutcome::DurabilityUncertain) {
        // Adopt what the store actually has, never the older view: a rename
        // that already reached the disk must not be replaced by the next add.
        sources_ = std::make_shared<SourcesModel>(failure.committed);
        sourcesUncertain_ = true;
        sourcesBlockedError_ = out.error;
    }
}

void StateWorker::publishSourceCommit(const StateResult& result) {
    const auto commit = std::make_shared<const SourcesModel>(*sources_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sourcesCommitted_ = commit;
        sourceCommits_.push_back(SourceCommit{result.id, sourceOutcomeFor(result.outcome),
                                              result.error, commit});
        while (sourceCommits_.size() > maxRetainedResults_) sourceCommits_.pop_front();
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

bool StateWorker::preferencesUnavailable(StateResult& out) const {
    if (preferencesBlocked_) {
        reject(out, preferencesBlockedStatus_,
               blockedMessage("preferences", preferencesBlockedStatus_,
                              preferencesBlockedError_, "reset it"));
        return true;
    }
    if (preferencesUncertain_) {
        reject(out, StoreStatus::DurabilityUncertain,
               blockedMessage("preferences", StoreStatus::DurabilityUncertain,
                              preferencesBlockedError_, "flush or reset it"));
        return true;
    }
    return false;
}

bool StateWorker::pinsUnavailable(StateResult& out) const {
    if (pinsBlocked_) {
        reject(out, pinsBlockedStatus_,
               blockedMessage("direct-play pins", pinsBlockedStatus_,
                              pinsBlockedError_, "reset it"));
        return true;
    }
    if (pinsUncertain_) {
        reject(out, StoreStatus::DurabilityUncertain,
               blockedMessage("direct-play pins", StoreStatus::DurabilityUncertain,
                              pinsBlockedError_, "flush or reset it"));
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

std::string StateWorker::preferencesPath() const {
    return directory_.path + "/" + kPreferencesFile;
}

std::string StateWorker::pinsPath() const {
    return directory_.path + "/" + kPinsFile;
}

std::string StateWorker::sourcesPath() const {
    return directory_.path + "/" + kSourcesFile;
}

StateResult StateWorker::refusedResult(StateRequestId id, std::string error) const {
    StateResult out;
    out.id = id;
    out.outcome = StateOutcome::Rejected;
    out.status = StoreStatus::Ok;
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
