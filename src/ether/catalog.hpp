#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ether/contract.hpp"
#include "ether/session.hpp"

// Read-only catalogue for the documented Silo listing endpoints
// (docs/ether/api.md §5.2 GET /api/v2/home/sections and §5.3
// GET /api/v2/catalog/items/{id}). Requests run on one worker thread; the
// frame thread only submits, cancels and polls immutable results. Cache entries
// are scoped by {serverId, accountId, profileId}; local-only links have their
// own separate scope. A settings or scope change invalidates the previous
// generation, so a late response cannot land in the new scope.
//
// No playable URI is built here: the contract exposes only file_id and a
// session stream that requires POST /api/v2/playback/start, which owner ruling
// 13 keeps disabled until the exact edition is bound across range reads and
// grant renewal. The reason code is published on Detail rows.
namespace ether {

inline constexpr const char* kCataloguePlayReasonCode = "ether_playback_requires_session";

struct CatalogueScope {
    std::string serverId;
    std::string accountId;
    std::string profileId;
    bool localOnly = false;

    static CatalogueScope localOnlyScope();
    // "local-only" for local links, otherwise "ether|<server>|<account>|<profile>".
    std::string key() const;
    bool operator==(const CatalogueScope&) const = default;
};

// The cache scope for one configured Ether session. Unusable settings keep the
// separate local-only scope so a manual link is never mixed with an account.
CatalogueScope catalogueScopeFor(const EtherSettings& settings);

enum class CatalogueState {
    Unconfigured, // no usable server/token: never fetched
    Loading,      // a request is in flight
    Loaded,       // the last request parsed; count names the titles/versions
    Offline,      // transport, HTTP or contract failure
    Unauthorized, // HTTP 401/403: credential or profile refused
};

const char* catalogueStateName(CatalogueState state);

struct CatalogueStatus {
    CatalogueState state = CatalogueState::Unconfigured;
    std::string reasonCode; // unconfigured, loading, loaded, transport, http_401, ...
    std::string reason;     // redacted detail; empty when not an error
    std::size_t count = 0;  // titles for Home; versions for Detail
    CatalogueScope scope;
};

enum class CatalogueRequestKind { None, Home, Detail };

// One immutable worker answer. `reason` is redacted before it leaves here.
struct CatalogueResult {
    std::uint64_t requestId = 0;
    std::uint64_t generation = 0;
    CatalogueRequestKind kind = CatalogueRequestKind::None;
    CatalogueState state = CatalogueState::Unconfigured;
    std::string reasonCode;
    std::string reason;
    std::string scopeKey;
    HomePage home;
    std::string contentId;
    ItemDetail detail;
    std::size_t count = 0;

    bool ok() const { return state == CatalogueState::Loaded; }
};

class CatalogueService {
public:
    static constexpr std::size_t kMaxPending = 16;

    CatalogueService();
    ~CatalogueService();
    CatalogueService(const CatalogueService&) = delete;
    CatalogueService& operator=(const CatalogueService&) = delete;

    // Adopts a session (and its transport/settings) on the frame thread. Any
    // in-flight or queued work from the previous generation is cancelled, and
    // a configured session queues one Home request.
    void applySession(EtherSession session);
    // Same settings change using the current transport (Ether settings route).
    void applySettings(const EtherSettings& settings);

    // Non-blocking frame-thread queries.
    CatalogueScope scope() const;
    CatalogueStatus status() const;
    std::optional<HomePage> cachedHome() const;
    std::optional<ItemDetail> cachedDetail(const std::string& contentId) const;
    EtherSettings settings() const;
    std::string redacted(std::string_view text) const;
    std::string description() const;
    std::uint64_t revision() const;
    // Session generation: incremented for every applied session/settings
    // change (including a same-scope credential replacement). Every result
    // names both this generation and its own request id.
    std::uint64_t generation() const;

    // Enqueues one documented request. Returns 0 when unconfigured or the
    // queue is full; the status then says why.
    std::uint64_t requestHome();
    std::uint64_t requestDetail(const std::string& contentId);
    void cancel(std::uint64_t requestId);
    // Non-blocking network stop: cancels in-flight work and asks the worker to
    // exit after its current transfer aborts. stopped()/joinIfStopped() are the
    // bounded-shutdown hooks; the destructor still joins unconditionally.
    void requestStop();
    bool stopped() const { return exited_.load(); }
    bool joinIfStopped();
    // Pops one completed result (newest last). Stale-scope results are dropped
    // by the worker and never appear here.
    std::optional<CatalogueResult> poll();

private:
    struct Request {
        std::uint64_t id = 0;
        std::uint64_t generation = 0;
        CatalogueRequestKind kind = CatalogueRequestKind::None;
        std::string scopeKey;
        std::string contentId;
    };

    struct ScopeCache {
        HomePage home;
        bool haveHome = false;
        std::size_t homeCount = 0;
        std::map<std::string, ItemDetail> details;
        bool capabilitiesKnown = false;
        HomeCapabilities capabilities;
        bool sectionItemLimitUnsupported = false;
    };

    void run();
    std::uint64_t enqueueLocked(CatalogueRequestKind kind, std::string contentId);
    CatalogueResult classify(const Request& request, const HttpResponse& response,
                             const EtherSession& session) const;
    void setStatusLocked(CatalogueState state, std::string reasonCode, std::string reason,
                         std::size_t count);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> pending_;
    std::deque<CatalogueResult> results_;
    // Immutable per-scope snapshots: the worker copies outside the lock and
    // swaps the shared_ptr under it, so frame-thread reads never copy or parse
    // a catalogue document while holding the mutex.
    std::map<std::string, std::shared_ptr<const ScopeCache>> caches_;
    EtherSession session_;
    CatalogueScope scope_ = CatalogueScope::localOnlyScope();
    CatalogueStatus status_;
    std::uint64_t generation_ = 1;
    std::uint64_t nextRequestId_ = 1;
    std::atomic<std::uint64_t> revision_{0};
    std::uint64_t activeRequestId_ = 0;
    std::set<std::uint64_t> cancelled_;
    std::stop_source activeStop_;
    bool shuttingDown_ = false;
    std::thread thread_;
    std::atomic<bool> exited_{false};
};

} // namespace ether
