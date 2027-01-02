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
#include "ether/direct_play.hpp"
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
    // Negotiated playback capabilities for the current session generation.
    // False for legacy/missing/unknown grant capabilities: catalogue only.
    bool capabilitiesKnown = false;
    bool directPlaySupported = false;
    std::string capabilitiesReason; // redacted diagnostics for capability negotiation
    std::string directPlayFeature;  // reserved, redacted diagnostics only
};

enum class CatalogueRequestKind {
    None,
    Home,
    Detail,
    DirectPlay,
    Seasons,
    Episodes,
    Search,
    MarkWatched,
    Dismiss,
    ContinueWatching,
    NextEpisode,
    SaveAudioPref,
    SaveSubtitlePref,
    SaveProgress,
    LiveVersions,
    Libraries,
    LibrarySections,
    ServerCollections,
    PersonalCollections,
    CollectionItems,
};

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
    std::optional<TitleCard> nextEpisode;
    int seasonNumber = 0;
    std::vector<SeriesChild> children;
    std::size_t count = 0;

    // Direct-play grant answer (kind == DirectPlay). `directPlayGrant` is an
    // in-memory capability: its URL/validator/renewal handle must never be
    // logged, serialized into /state or persisted as identity. The scalar
    // fields are already redacted/safe.
    bool directPlayOk = false;
    DirectPlayErrorKind directPlayError = DirectPlayErrorKind::None;
    DirectPlayReason directPlayReason = DirectPlayReason::Unknown;
    DirectPlayParseError directPlayParseError = DirectPlayParseError::Ok;
    long directPlayHttpStatus = 0;
    bool directPlayRetryable = false;
    std::string directPlayReasonCode; // frozen wire reason or local code
    std::string directPlayDetail;     // redacted
    std::string directPlaySelection;  // auto / explicit
    std::string directPlayItemId;
    std::string directPlayEditionId;
    std::string directPlayRepresentationId;
    int64_t directPlayByteLength = 0;
    std::string directPlayEtagFingerprint;
    std::string directPlayContentEncoding;
    uint64_t directPlayGrantGeneration = 0;
    uint64_t directPlayAttempt = 0;
    uint64_t directPlayOldGeneration = 0;
    DirectPlayDeadline directPlayDeadline;
    std::shared_ptr<const DirectPlayGrant> directPlayGrant;

    bool ok() const { return state == CatalogueState::Loaded; }
    // Safe JSON for diagnostics; never includes media URL, raw validator,
    // renewal handle, bearer token or grant id.
    std::string directPlaySafeJson() const;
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
    // Optional durable snapshot path for stale-while-revalidate Home launch.
    // Contains catalogue listing JSON only (never bearer tokens or play grants).
    void setHomeCachePath(std::string path);

    // Non-blocking frame-thread queries.
    CatalogueScope scope() const;
    CatalogueStatus status() const;
    std::optional<HomePage> cachedHome() const;
    std::shared_ptr<const HomePage> cachedHomeShared() const;
    std::optional<ItemDetail> cachedDetail(const std::string& contentId) const;
    std::shared_ptr<const ItemDetail> cachedDetailShared(const std::string& contentId) const;
    bool hasCachedDetail(const std::string& contentId) const;
    std::optional<std::vector<SeriesChild>> cachedSeasons(const std::string& seriesId) const;
    std::optional<std::vector<SeriesChild>> cachedEpisodes(const std::string& seriesId,
                                                           int seasonNumber) const;
    std::optional<std::vector<UserLibrary>> cachedLibraries() const;
    std::optional<HomePage> cachedLibrarySections(const std::string& libraryId) const;
    std::optional<std::vector<CollectionSummary>> cachedServerCollections() const;
    std::optional<std::vector<CollectionSummary>> cachedPersonalCollections() const;
    std::optional<std::vector<TitleCard>> cachedCollectionItems(
        const std::string& collectionId) const;
    bool liveVersionsLoaded(const std::string& contentId) const;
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
    std::uint64_t requestSeasons(const std::string& seriesId);
    std::uint64_t requestEpisodes(const std::string& seriesId, int seasonNumber);
    std::uint64_t requestSearch(const std::string& query);
    // Scrobble / user-data mutations (off-frame):
    //   MarkWatched -> POST /api/v2/watched/{id}
    //   Dismiss     -> PUT  /api/v2/not-interested/{id}
    std::uint64_t requestMarkWatched(const std::string& contentId);
    std::uint64_t requestDismiss(const std::string& contentId);
    std::uint64_t requestNextEpisode(const std::string& contentId);
    // Per-series track preference sync (off-frame, fire-and-forget):
    //   SaveAudioPref    -> PUT /api/v2/audio-prefs/{series_id}
    //   SaveSubtitlePref -> PUT /api/v2/subtitle-prefs/{series_id}
    std::uint64_t requestSaveAudioPref(const std::string& seriesId, const std::string& language);
    std::uint64_t requestSaveSubtitlePref(const std::string& seriesId, const std::string& language,
                                          const std::string& mode);
    std::uint64_t requestSaveProgress(const std::string& contentId, double positionSeconds,
                                      double durationSeconds, bool played,
                                      bool refresh = false);
    std::uint64_t requestLiveVersions(const std::string& contentId);
    std::uint64_t requestLibraries();
    std::uint64_t requestLibrarySections(const std::string& libraryId);
    std::uint64_t requestCollections();
    std::uint64_t requestCollectionItems(const std::string& collectionId,
                                         const std::string& libraryId, bool personal);
    // Direct-play grants run on the same bounded worker so profile/scope/
    // generation/request-id fencing and cancellation apply uniformly. Returns
    // 0 when unconfigured, queue full or the request selector is invalid.
    std::uint64_t requestDirectPlayAuto(const std::string& itemId);
    std::uint64_t requestDirectPlayExplicit(const std::string& itemId,
                                            const std::string& fileId);
    std::uint64_t requestDirectPlayExactPinned(const std::string& itemId,
                                               const std::string& editionId,
                                               const std::string& representationId,
                                               int64_t byteLength,
                                               const std::string& strongEtag);
    // Single-flight renewal keyed by (attempt, oldGrantGeneration). A duplicate
    // request while the same key is outstanding returns the same request id and
    // never issues a second transport call.
    std::uint64_t requestDirectPlayRenew(uint64_t attempt, uint64_t oldGrantGeneration,
                                         const DirectPlayGrant& grant);
    // Negotiated capability state for the current session generation (safe
    // snapshot; no credentials).
    bool capabilitiesKnown() const;
    bool directPlaySupported() const;
    std::optional<PlaybackCapabilities> capabilities() const;
    void cancel(std::uint64_t requestId);
    // Non-blocking network stop: cancels in-flight work and asks the worker to
    // exit after its current transfer aborts. stopped()/joinIfStopped() are the
    // bounded-shutdown hooks; the destructor still joins unconditionally.
    void requestStop();
    bool stopped() const { return exited_.load() && fastExited_.load(); }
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
        int seasonNumber = 0;
        std::string payload;
        std::string libraryId;
        bool personalCollection = false;
        bool progressCompleted = false;
        int retriesRemaining = 0;
        enum class GrantKind { None, Auto, Explicit, ExactPinned, Renew };
        GrantKind grantKind = GrantKind::None;
        std::string itemId;
        std::string fileId;
        std::string editionId;
        std::string representationId;
        int64_t byteLength = 0;
        std::string strongEtag;
        uint64_t attempt = 0;
        uint64_t oldGrantGeneration = 0;
        std::shared_ptr<const DirectPlayGrant> renewBase;
    };

    struct ScopeCache {
        HomePage home;
        bool haveHome = false;
        std::size_t homeCount = 0;
        std::map<std::string, ItemDetail> details;
        std::map<std::string, std::vector<SeriesChild>> seasons;
        std::map<std::pair<std::string, int>, std::vector<SeriesChild>> episodes;
        std::vector<UserLibrary> libraries;
        bool haveLibraries = false;
        std::map<std::string, HomePage> librarySections;
        std::vector<CollectionSummary> serverCollections;
        bool haveServerCollections = false;
        std::vector<CollectionSummary> personalCollections;
        bool havePersonalCollections = false;
        std::map<std::string, std::vector<TitleCard>> collectionItems;
        std::set<std::string> liveVersionsLoaded;
        bool capabilitiesKnown = false;
        HomeCapabilities capabilities;
        bool sectionItemLimitUnsupported = false;
    };

    static bool isFastLaneKind(CatalogueRequestKind kind);
    void run(bool fastLane);
    std::uint64_t enqueueLocked(CatalogueRequestKind kind, std::string contentId);
    std::uint64_t enqueueGrantLocked(Request request);
    CatalogueResult classify(const Request& request, const HttpResponse& response,
                             const EtherSession& session) const;
    CatalogueResult directPlayResult(const Request& request, const DirectPlayResult& result,
                                     const EtherSession& session, uint64_t generation) const;
    void setStatusLocked(CatalogueState state, std::string reasonCode, std::string reason,
                         std::size_t count);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> pending_;
    std::deque<CatalogueResult> results_;
    // Immutable per-scope snapshots: workers copy outside the lock where needed
    // and swap the shared_ptr atomically under mutex_, so frame-thread reads
    // never copy or parse a catalogue document while holding the mutex.
    std::map<std::string, std::shared_ptr<const ScopeCache>> caches_;
    EtherSession session_;
    CatalogueScope scope_ = CatalogueScope::localOnlyScope();
    std::string homeCachePath_;
    CatalogueStatus status_;
    // Shared immutable capability snapshot for the current generation.
    std::shared_ptr<const PlaybackCapabilities> capabilities_;
    bool capabilitiesKnown_ = false;
    std::uint64_t capNegotiatedGen_ = 0;
    std::string capNegotiatedScope_;
    bool capNegotiating_ = false;
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> activeRenewals_;
    std::uint64_t grantGenerationSeq_ = 0;
    std::uint64_t generation_ = 1;
    std::uint64_t nextRequestId_ = 1;
    std::atomic<std::uint64_t> revision_{0};
    std::uint64_t activeRequestId_ = 0;
    std::uint64_t fastActiveRequestId_ = 0;
    std::set<std::uint64_t> cancelled_;
    std::stop_source activeStop_;
    std::stop_source fastActiveStop_;
    bool shuttingDown_ = false;
    std::thread thread_;
    std::thread fastThread_;
    std::atomic<bool> exited_{false};
    std::atomic<bool> fastExited_{false};
};

} // namespace ether
