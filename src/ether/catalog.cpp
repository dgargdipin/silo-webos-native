#include "ether/catalog.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <utility>
#ifdef __linux__
#include <sys/resource.h>
#endif

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "player/artifact_hash.hpp"

namespace ether {
namespace {

constexpr const char* kHomeSectionsPath = "/api/v2/home/sections";       // api.md §5.2
constexpr const char* kHomeCapabilitiesPath = "/api/v2/home/capabilities"; // api.md §5.1
constexpr const char* kItemDetailPrefix = "/api/v2/catalog/items/";     // api.md §5.3
constexpr const char* kSeriesPrefix = "/api/v2/catalog/series/";
constexpr const char* kCatalogSearchPath = "/api/v2/catalog";

std::string pathSegment(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            char chunk[4];
            std::snprintf(chunk, sizeof chunk, "%%%02X", c);
            out += chunk;
        }
    }
    return out;
}

std::string refusalReason(const HttpResponse& response, const EtherSession& session) {
    const Parsed<ApiProblem> problem = parseApiProblem(response.body);
    if (problem.ok() && !problem.value.detail.empty()) {
        return session.redacted(problem.value.detail);
    }
    if (!response.detail.empty()) return session.redacted(response.detail);
    return "HTTP " + std::to_string(response.status);
}

std::size_t countHomeTitles(const HomePage& page) {
    std::set<std::string> unique;
    std::size_t total = 0;
    for (const HomeSection& section : page.sections) {
        for (const TitleCard& card : section.items) {
            ++total;
            if (!card.contentId.empty()) unique.insert(card.contentId);
        }
    }
    return unique.empty() ? total : unique.size();
}

bool containsToken(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

bool unsupportedItemLimit(const HttpResponse& response) {
    if (response.status != 422) return false;
    const std::string& body = response.body;
    const std::string& detail = response.detail;
    return containsToken(body, "query.item_limit") ||
           containsToken(body, "unknown_parameter") ||
           containsToken(detail, "query.item_limit") ||
           containsToken(detail, "unknown_parameter");
}

} // namespace

CatalogueScope CatalogueScope::localOnlyScope() {
    CatalogueScope scope;
    scope.localOnly = true;
    return scope;
}

std::string CatalogueScope::key() const {
    if (localOnly) return "local-only";
    return "ether|" + serverId + "|" + accountId + "|" + profileId;
}

namespace {
std::string sanitizeScopeServerId(std::string value) {
    // Scope keys are persisted inside DirectPlayPin and progress identities,
    // which reject "://" so signed URLs can never enter durable stores.
    for (std::size_t pos = value.find("://"); pos != std::string::npos;
         pos = value.find("://", pos)) {
        value.replace(pos, 3, "-");
    }
    return value;
}
} // namespace

CatalogueScope catalogueScopeFor(const EtherSettings& settings) {
    const SettingsCheck check = checkSettings(settings);
    if (!check.ok) return CatalogueScope::localOnlyScope();
    CatalogueScope scope;
    scope.serverId = sanitizeScopeServerId(
        settings.serverId.empty() ? check.normalizedBaseUrl : settings.serverId);
    scope.accountId = settings.accountId;
    scope.profileId = settings.profileId;
    scope.localOnly = false;
    return scope;
}

const char* catalogueStateName(CatalogueState state) {
    switch (state) {
        case CatalogueState::Unconfigured: return "unconfigured";
        case CatalogueState::Loading: return "loading";
        case CatalogueState::Loaded: return "loaded";
        case CatalogueState::Offline: return "offline";
        case CatalogueState::Unauthorized: return "unauthorized";
    }
    return "offline";
}

bool CatalogueService::isFastLaneKind(CatalogueRequestKind kind) {
    switch (kind) {
        case CatalogueRequestKind::DirectPlay:
        case CatalogueRequestKind::Detail:
        case CatalogueRequestKind::Seasons:
        case CatalogueRequestKind::Episodes:
        case CatalogueRequestKind::Search:
        case CatalogueRequestKind::NextEpisode:
            return true;
        default:
            return false;
    }
}

CatalogueService::CatalogueService() {
    status_.state = CatalogueState::Unconfigured;
    status_.reasonCode = "unconfigured";
    status_.reason = checkSettings(EtherSettings{}).reason;
    status_.scope = scope_;
    thread_ = std::thread([this] { run(false); });
    fastThread_ = std::thread([this] { run(true); });
}

CatalogueService::~CatalogueService() {
    requestStop();
    if (thread_.joinable()) thread_.join();
    if (fastThread_.joinable()) fastThread_.join();
}

void CatalogueService::requestStop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shuttingDown_ = true;
        activeStop_.request_stop();
        fastActiveStop_.request_stop();
        pending_.clear();
        results_.clear();
    }
    cv_.notify_all();
}

bool CatalogueService::joinIfStopped() {
    if (!exited_.load() || !fastExited_.load()) return false;
    if (thread_.joinable()) thread_.join();
    if (fastThread_.joinable()) fastThread_.join();
    return true;
}

void CatalogueService::applySession(EtherSession session) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session.settings());
        const CatalogueScope nextScope = catalogueScopeFor(session.settings());
        const bool sameScope = nextScope.key() == scope_.key();
        ++generation_;
        // Every scope or credential change fences queued work, the active
        // transfer and any unpublished result from the previous generation.
        activeStop_.request_stop();
        activeStop_ = std::stop_source{};
        activeRequestId_ = 0;
        fastActiveStop_.request_stop();
        fastActiveStop_ = std::stop_source{};
        fastActiveRequestId_ = 0;
        pending_.clear();
        cancelled_.clear();
        results_.clear();
        activeRenewals_.clear();
        capabilities_.reset();
        capabilitiesKnown_ = false;
        capNegotiatedGen_ = 0;
        capNegotiatedScope_.clear();
        capNegotiating_ = false;
        session_ = std::move(session);
        scope_ = nextScope;
        status_.capabilitiesKnown = false;
        status_.directPlaySupported = false;
        status_.capabilitiesReason.clear();
        // A same-scope settings change (e.g. a new token) discards what the old
        // credential fetched; switching away leaves the old scope's bucket
        // intact under its own key.
        if (sameScope) caches_.erase(scope_.key());
        if (!check.ok) {
            setStatusLocked(CatalogueState::Unconfigured, "unconfigured", check.reason, 0);
        } else if (session_.settings().token.empty()) {
            setStatusLocked(CatalogueState::Unconfigured, "unconfigured",
                            "no bearer token: the catalogue route needs a viewer credential", 0);
        } else {
            const auto cache = caches_.find(scope_.key());
            const bool cached = cache != caches_.end() && cache->second && cache->second->haveHome;
            setStatusLocked(CatalogueState::Unconfigured, "unconfigured", "catalogue not loaded",
                            cached ? cache->second->homeCount : 0);
            enqueueLocked(CatalogueRequestKind::Home, {});
        }
        revision_.fetch_add(1);
    }
    cv_.notify_all();
}

void CatalogueService::applySettings(const EtherSettings& settings) {
    Transport transport;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        transport = session_.transport();
    }
    applySession(EtherSession(std::move(transport), settings));
}

void CatalogueService::setHomeCachePath(std::string path) {
    std::lock_guard<std::mutex> lock(mutex_);
    homeCachePath_ = std::move(path);
}

CatalogueScope CatalogueService::scope() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return scope_;
}

CatalogueStatus CatalogueService::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

std::optional<HomePage> CatalogueService::cachedHome() const {
    if (auto shared = cachedHomeShared()) return *shared;
    return std::nullopt;
}

std::shared_ptr<const HomePage> CatalogueService::cachedHomeShared() const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache || !cache->haveHome) return nullptr;
    return std::shared_ptr<const HomePage>(cache, &cache->home);
}

std::optional<ItemDetail> CatalogueService::cachedDetail(const std::string& contentId) const {
    if (auto shared = cachedDetailShared(contentId)) return *shared;
    return std::nullopt;
}

std::shared_ptr<const ItemDetail> CatalogueService::cachedDetailShared(
    const std::string& contentId) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache) return nullptr;
    const auto it = cache->details.find(contentId);
    if (it == cache->details.end()) return nullptr;
    return std::shared_ptr<const ItemDetail>(cache, &it->second);
}

bool CatalogueService::hasCachedDetail(const std::string& contentId) const {
    return cachedDetailShared(contentId) != nullptr;
}

std::optional<std::vector<SeriesChild>> CatalogueService::cachedSeasons(
    const std::string& seriesId) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache) return std::nullopt;
    const auto it = cache->seasons.find(seriesId);
    if (it == cache->seasons.end()) return std::nullopt;
    return it->second;
}

std::optional<std::vector<SeriesChild>> CatalogueService::cachedEpisodes(
    const std::string& seriesId, int seasonNumber) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache) return std::nullopt;
    const auto it = cache->episodes.find({seriesId, seasonNumber});
    if (it == cache->episodes.end()) return std::nullopt;
    return it->second;
}

std::optional<std::vector<UserLibrary>> CatalogueService::cachedLibraries() const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache || !cache->haveLibraries) return std::nullopt;
    return cache->libraries;
}

std::optional<HomePage> CatalogueService::cachedLibrarySections(
    const std::string& libraryId) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache) return std::nullopt;
    const auto it = cache->librarySections.find(libraryId);
    if (it == cache->librarySections.end()) return std::nullopt;
    return it->second;
}

std::optional<std::vector<CollectionSummary>> CatalogueService::cachedServerCollections() const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache || !cache->haveServerCollections) return std::nullopt;
    return cache->serverCollections;
}

std::optional<std::vector<CollectionSummary>> CatalogueService::cachedPersonalCollections() const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache || !cache->havePersonalCollections) return std::nullopt;
    return cache->personalCollections;
}

std::optional<std::vector<TitleCard>> CatalogueService::cachedCollectionItems(
    const std::string& collectionId) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache) return std::nullopt;
    const auto it = cache->collectionItems.find(collectionId);
    if (it == cache->collectionItems.end()) return std::nullopt;
    return it->second;
}

bool CatalogueService::liveVersionsLoaded(const std::string& contentId) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    return cache && cache->liveVersionsLoaded.contains(contentId);
}

EtherSettings CatalogueService::settings() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_.settings();
}

std::string CatalogueService::redacted(std::string_view text) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_.redacted(text);
}

std::string CatalogueService::description() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_.description();
}

std::uint64_t CatalogueService::revision() const { return revision_.load(); }

std::uint64_t CatalogueService::generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

void CatalogueService::setStatusLocked(CatalogueState state, std::string reasonCode,
                                       std::string reason, std::size_t count) {
    status_.state = state;
    status_.reasonCode = std::move(reasonCode);
    status_.reason = reason.empty() ? std::string() : session_.redacted(reason);
    status_.count = count;
    status_.scope = scope_;
}

std::uint64_t CatalogueService::enqueueLocked(CatalogueRequestKind kind, std::string contentId) {
    if (pending_.size() >= kMaxPending) {
        setStatusLocked(CatalogueState::Offline, "queue_full",
                        "catalogue request queue is full", 0);
        revision_.fetch_add(1);
        return 0;
    }
    Request request;
    request.id = nextRequestId_++;
    request.generation = generation_;
    request.kind = kind;
    request.scopeKey = scope_.key();
    request.contentId = std::move(contentId);
    pending_.push_back(request);
    if (kind == CatalogueRequestKind::Home) {
        const auto cache = caches_.find(scope_.key());
        const std::size_t count =
            cache != caches_.end() && cache->second && cache->second->haveHome
                ? cache->second->homeCount
                : 0;
        setStatusLocked(CatalogueState::Loading, "loading", {}, count);
        revision_.fetch_add(1);
    }
    return request.id;
}

std::uint64_t CatalogueService::requestHome() {
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok) {
            setStatusLocked(CatalogueState::Unconfigured, "unconfigured", check.reason, 0);
            revision_.fetch_add(1);
            return 0;
        }
        if (session_.settings().token.empty()) {
            setStatusLocked(CatalogueState::Unconfigured, "unconfigured",
                            "no bearer token: the catalogue route needs a viewer credential", 0);
            revision_.fetch_add(1);
            return 0;
        }
        id = enqueueLocked(CatalogueRequestKind::Home, {});
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestDetail(const std::string& contentId) {
    if (contentId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        id = enqueueLocked(CatalogueRequestKind::Detail, contentId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestSeasons(const std::string& seriesId) {
    if (seriesId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        id = enqueueLocked(CatalogueRequestKind::Seasons, seriesId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestEpisodes(const std::string& seriesId, int seasonNumber) {
    if (seriesId.empty() || seasonNumber < 0) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        for (const Request& queued : pending_) {
            if (queued.kind == CatalogueRequestKind::Episodes &&
                queued.contentId == seriesId && queued.seasonNumber == seasonNumber) {
                return queued.id;
            }
        }
        if (pending_.size() >= kMaxPending) return 0;
        Request request;
        request.id = nextRequestId_++;
        request.generation = generation_;
        request.kind = CatalogueRequestKind::Episodes;
        request.scopeKey = scope_.key();
        request.contentId = seriesId;
        request.seasonNumber = seasonNumber;
        pending_.push_back(std::move(request));
        id = pending_.back().id;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestSearch(const std::string& query) {
    if (query.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        // Replace any older queued Search so typing stays snappy.
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [](const Request& r) {
                                          return r.kind == CatalogueRequestKind::Search;
                                      }),
                       pending_.end());
        if (pending_.size() >= kMaxPending) return 0;
        Request request;
        request.id = nextRequestId_++;
        request.generation = generation_;
        request.kind = CatalogueRequestKind::Search;
        request.scopeKey = scope_.key();
        request.contentId = query;
        pending_.push_back(std::move(request));
        id = pending_.back().id;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestMarkWatched(const std::string& contentId) {
    if (contentId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        id = enqueueLocked(CatalogueRequestKind::MarkWatched, contentId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestDismiss(const std::string& contentId) {
    if (contentId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        id = enqueueLocked(CatalogueRequestKind::Dismiss, contentId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestNextEpisode(const std::string& contentId) {
    if (contentId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [](const Request& r) {
                                          return r.kind == CatalogueRequestKind::NextEpisode;
                                      }),
                       pending_.end());
        id = enqueueLocked(CatalogueRequestKind::NextEpisode, contentId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestSaveAudioPref(const std::string& seriesId,
                                                     const std::string& language) {
    if (seriesId.empty() || language.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        // Coalesce repeated picks for the same series while queued.
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [&](const Request& r) {
                                          return r.kind == CatalogueRequestKind::SaveAudioPref &&
                                                 r.contentId == seriesId;
                                      }),
                       pending_.end());
        if (pending_.size() >= kMaxPending) return 0;
        Request request;
        request.id = nextRequestId_++;
        request.generation = generation_;
        request.kind = CatalogueRequestKind::SaveAudioPref;
        request.scopeKey = scope_.key();
        request.contentId = seriesId;
        request.payload = nlohmann::json{{"audio_language", language}}.dump();
        pending_.push_back(std::move(request));
        id = pending_.back().id;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestSaveSubtitlePref(const std::string& seriesId,
                                                        const std::string& language,
                                                        const std::string& mode) {
    if (seriesId.empty() || (language.empty() && mode.empty())) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [&](const Request& r) {
                                          return r.kind == CatalogueRequestKind::SaveSubtitlePref &&
                                                 r.contentId == seriesId;
                                      }),
                       pending_.end());
        if (pending_.size() >= kMaxPending) return 0;
        nlohmann::json body = nlohmann::json::object();
        if (!language.empty()) body["subtitle_language"] = language;
        if (!mode.empty()) body["subtitle_mode"] = mode;
        Request request;
        request.id = nextRequestId_++;
        request.generation = generation_;
        request.kind = CatalogueRequestKind::SaveSubtitlePref;
        request.scopeKey = scope_.key();
        request.contentId = seriesId;
        request.payload = body.dump();
        pending_.push_back(std::move(request));
        id = pending_.back().id;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestSaveProgress(const std::string& contentId,
                                                    double positionSeconds,
                                                    double durationSeconds,
                                                    bool played, bool refresh) {
    if (contentId.empty() || positionSeconds < 0.0) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [&](const Request& r) {
                                          return r.kind == CatalogueRequestKind::SaveProgress &&
                                                 r.contentId == contentId;
                                      }),
                       pending_.end());
        if (pending_.size() >= kMaxPending) return 0;
        Request request;
        request.id = nextRequestId_++;
        request.generation = generation_;
        request.kind = CatalogueRequestKind::SaveProgress;
        request.scopeKey = scope_.key();
        request.contentId = contentId;
        request.progressCompleted =
            played || (durationSeconds > 0.0 && positionSeconds >= 0.90 * durationSeconds);
        request.payload = nlohmann::json{
            {"position_seconds", positionSeconds},
            {"duration_seconds", std::max(0.0, durationSeconds)},
            {"played", played},
            {"refresh", played || refresh || request.progressCompleted},
        }.dump();
        pending_.push_back(std::move(request));
        id = pending_.back().id;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestLiveVersions(const std::string& contentId) {
    if (contentId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        for (const Request& q : pending_) {
            if (q.kind == CatalogueRequestKind::LiveVersions && q.contentId == contentId)
                return q.id;
        }
        id = enqueueLocked(CatalogueRequestKind::LiveVersions, contentId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestLibraries() {
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        for (const Request& q : pending_) {
            if (q.kind == CatalogueRequestKind::Libraries) return q.id;
        }
        id = enqueueLocked(CatalogueRequestKind::Libraries, {});
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestLibrarySections(const std::string& libraryId) {
    if (libraryId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        for (const Request& q : pending_) {
            if (q.kind == CatalogueRequestKind::LibrarySections && q.contentId == libraryId)
                return q.id;
        }
        id = enqueueLocked(CatalogueRequestKind::LibrarySections, libraryId);
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestCollections() {
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        const bool hasServer = std::any_of(pending_.begin(), pending_.end(), [](const Request& q) {
            return q.kind == CatalogueRequestKind::ServerCollections;
        });
        if (!hasServer) id = enqueueLocked(CatalogueRequestKind::ServerCollections, {});
        const bool hasPersonal = std::any_of(pending_.begin(), pending_.end(), [](const Request& q) {
            return q.kind == CatalogueRequestKind::PersonalCollections;
        });
        if (!hasPersonal) {
            const auto pid = enqueueLocked(CatalogueRequestKind::PersonalCollections, {});
            if (id == 0) id = pid;
        }
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestCollectionItems(const std::string& collectionId,
                                                       const std::string& libraryId,
                                                       bool personal) {
    if (collectionId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        for (const Request& q : pending_) {
            if (q.kind == CatalogueRequestKind::CollectionItems && q.contentId == collectionId)
                return q.id;
        }
        if (pending_.size() >= kMaxPending) return 0;
        Request request;
        request.id = nextRequestId_++;
        request.generation = generation_;
        request.kind = CatalogueRequestKind::CollectionItems;
        request.scopeKey = scope_.key();
        request.contentId = collectionId;
        request.libraryId = libraryId;
        request.personalCollection = personal;
        pending_.push_back(std::move(request));
        id = pending_.back().id;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::enqueueGrantLocked(Request request) {
    if (pending_.size() >= kMaxPending) {
        revision_.fetch_add(1);
        return 0;
    }
    request.id = nextRequestId_++;
    request.generation = generation_;
    request.kind = CatalogueRequestKind::DirectPlay;
    request.scopeKey = scope_.key();
    pending_.push_back(std::move(request));
    return pending_.back().id;
}

std::uint64_t CatalogueService::requestDirectPlayAuto(const std::string& itemId) {
    if (itemId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        Request request;
        request.grantKind = Request::GrantKind::Auto;
        request.itemId = itemId;
        id = enqueueGrantLocked(std::move(request));
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestDirectPlayExplicit(const std::string& itemId,
                                                          const std::string& fileId) {
    if (itemId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        Request request;
        request.grantKind = Request::GrantKind::Explicit;
        request.itemId = itemId;
        request.fileId = fileId;
        id = enqueueGrantLocked(std::move(request));
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestDirectPlayExactPinned(
    const std::string& itemId, const std::string& editionId, const std::string& representationId,
    int64_t byteLength, const std::string& strongEtag) {
    if (itemId.empty()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        Request request;
        request.grantKind = Request::GrantKind::ExactPinned;
        request.itemId = itemId;
        request.editionId = editionId;
        request.representationId = representationId;
        request.byteLength = byteLength;
        request.strongEtag = strongEtag;
        id = enqueueGrantLocked(std::move(request));
    }
    cv_.notify_all();
    return id;
}

std::uint64_t CatalogueService::requestDirectPlayRenew(uint64_t attempt,
                                                       uint64_t oldGrantGeneration,
                                                       const DirectPlayGrant& grant) {
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const SettingsCheck check = checkSettings(session_.settings());
        if (!check.ok || session_.settings().token.empty()) return 0;
        const std::pair<uint64_t, uint64_t> key{attempt, oldGrantGeneration};
        const auto active = activeRenewals_.find(key);
        if (active != activeRenewals_.end()) return active->second;
        Request request;
        request.grantKind = Request::GrantKind::Renew;
        request.itemId = grant.itemId;
        request.attempt = attempt;
        request.oldGrantGeneration = oldGrantGeneration;
        request.renewBase = std::make_shared<const DirectPlayGrant>(grant);
        id = enqueueGrantLocked(std::move(request));
        if (id == 0) return 0;
        activeRenewals_[key] = id;
    }
    cv_.notify_all();
    return id;
}

bool CatalogueService::capabilitiesKnown() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capabilitiesKnown_;
}

bool CatalogueService::directPlaySupported() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capabilitiesKnown_ && capabilities_ && capabilities_->supportsDirectPlayGrants();
}

std::optional<PlaybackCapabilities> CatalogueService::capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!capabilities_) return std::nullopt;
    return *capabilities_;
}

std::string CatalogueResult::directPlaySafeJson() const {
    nlohmann::json doc{{"kind", "directPlay"},
                       {"ok", directPlayOk},
                       {"error", directPlayErrorKindName(directPlayError)},
                       {"reasonCode", directPlayReasonCode},
                       {"reason", directPlayReason == DirectPlayReason::Unknown
                                      ? nullptr
                                      : nlohmann::json(directPlayReasonName(directPlayReason))},
                       {"httpStatus", directPlayHttpStatus > 0 ? nlohmann::json(directPlayHttpStatus)
                                                              : nlohmann::json(nullptr)},
                       {"retryable", directPlayRetryable},
                       {"detail", directPlayDetail},
                       {"selection", directPlaySelection},
                       {"itemId", directPlayItemId},
                       {"editionId", directPlayEditionId},
                       {"representationId", directPlayRepresentationId},
                       {"byteLength", directPlayByteLength},
                       {"etagFingerprint", directPlayEtagFingerprint},
                       {"contentEncoding", directPlayContentEncoding},
                       {"grantGeneration", directPlayGrantGeneration},
                       {"oldGrantGeneration", directPlayOldGeneration},
                       {"attempt", directPlayAttempt}};
    return doc.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void CatalogueService::cancel(std::uint64_t requestId) {
    if (requestId == 0) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [requestId](const Request& request) {
                                          return request.id == requestId;
                                      }),
                       pending_.end());
        results_.erase(std::remove_if(results_.begin(), results_.end(),
                                      [requestId](const CatalogueResult& result) {
                                          return result.requestId == requestId;
                                      }),
                       results_.end());
        for (auto it = activeRenewals_.begin(); it != activeRenewals_.end();) {
            if (it->second == requestId)
                it = activeRenewals_.erase(it);
            else
                ++it;
        }
        if (activeRequestId_ == requestId) {
            cancelled_.insert(requestId);
            activeStop_.request_stop();
        }
        if (fastActiveRequestId_ == requestId) {
            cancelled_.insert(requestId);
            fastActiveStop_.request_stop();
        }
    }
    cv_.notify_all();
}

std::optional<CatalogueResult> CatalogueService::poll() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (results_.empty()) return std::nullopt;
    CatalogueResult result = std::move(results_.front());
    results_.pop_front();
    return result;
}

CatalogueResult CatalogueService::directPlayResult(const Request& request,
                                                   const DirectPlayResult& result,
                                                   const EtherSession& session,
                                                   uint64_t generation) const {
    CatalogueResult out;
    out.requestId = request.id;
    out.generation = generation;
    out.kind = CatalogueRequestKind::DirectPlay;
    out.scopeKey = request.scopeKey;
    out.directPlayOk = result.ok;
    out.directPlayError = result.error;
    out.directPlayReason = result.reason;
    out.directPlayParseError = result.parseError;
    out.directPlayHttpStatus = result.httpStatus;
    out.directPlayRetryable = result.retryable;
    out.directPlayReasonCode =
        !result.problem.reason.empty()
            ? result.problem.reason
            : (result.reason == DirectPlayReason::Unknown
                   ? std::string(directPlayErrorKindName(result.error))
                   : std::string(directPlayReasonName(result.reason)));
    out.directPlayDetail = session.redacted(media::redactText(result.detail));
    out.directPlayAttempt = request.attempt;
    out.directPlayOldGeneration = request.oldGrantGeneration;
    out.directPlayGrantGeneration = request.oldGrantGeneration + 1;
    if (result.ok) {
        auto grant = std::make_shared<DirectPlayGrant>(result.grant);
        out.directPlayGrant = grant;
        out.directPlaySelection = grant->selection;
        out.directPlayItemId = grant->itemId;
        out.directPlayEditionId = grant->editionId;
        out.directPlayRepresentationId = grant->representationId;
        out.directPlayByteLength = grant->byteLength;
        out.directPlayContentEncoding = grant->contentEncoding;
        out.directPlayEtagFingerprint =
            player::sha256Hex(grant->strongEtag.data(), grant->strongEtag.size()).substr(0, 16);
        out.directPlayDeadline = result.deadline;
    } else {
        // Preserve the requested pin in safe form so callers can keep typed
        // failure context without the request's bearer/secret fields.
        out.directPlayItemId = request.itemId;
        out.directPlaySelection =
            request.grantKind == Request::GrantKind::Auto ? "auto" : "explicit";
    }
    return out;
}

CatalogueResult CatalogueService::classify(const Request& request, const HttpResponse& response,
                                           const EtherSession& session) const {
    CatalogueResult out;
    out.requestId = request.id;
    out.generation = request.generation;
    out.kind = request.kind;
    out.scopeKey = request.scopeKey;
    out.contentId = request.contentId;
    out.seasonNumber = request.seasonNumber;

    if (response.status == 401 || response.status == 403) {
        out.state = CatalogueState::Unauthorized;
        out.reasonCode = "http_" + std::to_string(response.status);
        out.reason = session.redacted(refusalReason(response, session));
        return out;
    }
    // The real transport reports a non-2xx as HttpError::Status with the status
    // still set; classify that by the code and the server's own detail.
    if (response.error == HttpError::Status || response.status != 200) {
        if (response.status <= 0) {
            out.state = CatalogueState::Offline;
            out.reasonCode = httpErrorName(response.error);
            out.reason = session.redacted(response.detail);
            return out;
        }
        out.state = CatalogueState::Offline;
        out.reasonCode = "http_" + std::to_string(response.status);
        out.reason = session.redacted(refusalReason(response, session));
        return out;
    }
    if (response.error != HttpError::Ok) {
        out.state = CatalogueState::Offline;
        out.reasonCode = httpErrorName(response.error);
        out.reason = session.redacted(response.detail);
        return out;
    }
    if (request.kind == CatalogueRequestKind::Home) {
        const Parsed<HomePage> parsed = parseHomePage(response.body);
        if (!parsed.ok()) {
            out.state = CatalogueState::Offline;
            out.reasonCode = std::string("contract_") + contractErrorName(parsed.error);
            out.reason = session.redacted("catalogue document refused: " +
                                          std::string(contractErrorName(parsed.error)) + ": " +
                                          parsed.detail);
            return out;
        }
        out.home = parsed.value;
        out.count = countHomeTitles(out.home);
        out.state = CatalogueState::Loaded;
        out.reasonCode = "loaded";
        return out;
    }
    if (request.kind == CatalogueRequestKind::Seasons ||
        request.kind == CatalogueRequestKind::Episodes ||
        request.kind == CatalogueRequestKind::Search) {
        const Parsed<std::vector<SeriesChild>> parsed = parseSeriesChildren(response.body);
        if (!parsed.ok()) {
            out.state = CatalogueState::Offline;
            out.reasonCode = std::string("contract_") + contractErrorName(parsed.error);
            out.reason = session.redacted("series children refused: " +
                                          std::string(contractErrorName(parsed.error)) + ": " +
                                          parsed.detail);
            return out;
        }
        out.children = parsed.value;
        out.count = out.children.size();
        out.state = CatalogueState::Loaded;
        out.reasonCode = "loaded";
        return out;
    }
    if (request.kind == CatalogueRequestKind::LiveVersions) {
        const Parsed<std::vector<MediaVersion>> parsed = parseItemVersions(response.body);
        if (!parsed.ok()) {
            out.state = CatalogueState::Offline;
            out.reasonCode = std::string("contract_") + contractErrorName(parsed.error);
            out.reason = session.redacted("versions document refused: " +
                                          std::string(contractErrorName(parsed.error)) + ": " +
                                          parsed.detail);
            return out;
        }
        out.detail.contentId = out.contentId;
        out.detail.versions = parsed.value;
        std::size_t explicitCount = 0;
        for (const MediaVersion& v : out.detail.versions) {
            if (!v.placeholder && !v.autoSlot) ++explicitCount;
        }
        out.count = explicitCount;
        out.state = CatalogueState::Loaded;
        out.reasonCode = "loaded";
        return out;
    }
    const Parsed<ItemDetail> parsed = parseItemDetail(response.body);
    if (!parsed.ok()) {
        out.state = CatalogueState::Offline;
        out.reasonCode = std::string("contract_") + contractErrorName(parsed.error);
        out.reason = session.redacted("catalogue document refused: " +
                                      std::string(contractErrorName(parsed.error)) + ": " +
                                      parsed.detail);
        return out;
    }
    if (!out.contentId.empty() && !parsed.value.contentId.empty() &&
        parsed.value.contentId != out.contentId) {
        // Refuse mismatched Detail responses so a stale reply for another item
        // can never populate the requested card's actions (F103).
        out.state = CatalogueState::Offline;
        out.reasonCode = "contract_content_id_mismatch";
        out.reason = "catalogue detail returned a different item id";
        return out;
    }
    out.detail = parsed.value;
    out.count = out.detail.versions.size();
    out.state = CatalogueState::Loaded;
    out.reasonCode = "loaded";
    return out;
}

void CatalogueService::run(bool fastLane) {
#ifdef __linux__
    // Yield CPU priority to the 60 Hz UI render thread and Wayland compositor.
    setpriority(PRIO_PROCESS, 0, fastLane ? 5 : 10);
#endif
    std::stop_source& laneStop = fastLane ? fastActiveStop_ : activeStop_;
    std::uint64_t& laneActiveId = fastLane ? fastActiveRequestId_ : activeRequestId_;
    std::atomic<bool>& laneExited = fastLane ? fastExited_ : exited_;

    std::string discoveredProfileId;
    uint64_t profileGeneration = 0;
    std::string profileScope;
    for (;;) {
        Request request;
        EtherSession session;
        std::stop_token cancel;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto hasLaneWork = [this, fastLane]() {
                for (const Request& r : pending_) {
                    if (isFastLaneKind(r.kind) == fastLane) return true;
                }
                return false;
            };
            cv_.wait(lock, [&] { return shuttingDown_ || hasLaneWork(); });
            if (!hasLaneWork()) {
                // Shutting down and drained: publish completion before exiting.
                laneExited.store(true);
                return;
            }
            // Within each lane, dispatch interactive requests ahead of bulk fetches.
            const auto requestPriority = [](CatalogueRequestKind kind) {
                switch (kind) {
                    case CatalogueRequestKind::DirectPlay: return 0;
                    case CatalogueRequestKind::Detail:
                    case CatalogueRequestKind::LiveVersions:
                    case CatalogueRequestKind::Seasons:
                    case CatalogueRequestKind::Episodes:
                    case CatalogueRequestKind::Search:
                    case CatalogueRequestKind::CollectionItems: return 1;
                    case CatalogueRequestKind::MarkWatched:
                    case CatalogueRequestKind::Dismiss:
                    case CatalogueRequestKind::ContinueWatching:
                    case CatalogueRequestKind::NextEpisode:
                    case CatalogueRequestKind::SaveAudioPref:
                    case CatalogueRequestKind::SaveSubtitlePref:
                    case CatalogueRequestKind::SaveProgress: return 2;
                    default: return 3;
                }
            };
            std::size_t bestIdx = pending_.size();
            int bestPrio = 99;
            for (std::size_t idx = 0; idx < pending_.size(); ++idx) {
                if (isFastLaneKind(pending_[idx].kind) != fastLane) continue;
                const int p = requestPriority(pending_[idx].kind);
                if (p < bestPrio) {
                    bestPrio = p;
                    bestIdx = idx;
                    if (bestPrio == 0) break;
                }
            }
            if (bestIdx >= pending_.size()) continue;
            request = std::move(pending_[bestIdx]);
            pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(bestIdx));
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                cancelled_.erase(request.id);
                for (auto it = activeRenewals_.begin(); it != activeRenewals_.end();) {
                    if (it->second == request.id)
                        it = activeRenewals_.erase(it);
                    else
                        ++it;
                }
                continue;
            }
            laneStop = std::stop_source{};
            cancel = laneStop.get_token();
            laneActiveId = request.id;
            session = session_;
        }

        const auto isStale = [&]() {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool stale = shuttingDown_ || request.generation != generation_ ||
                               request.scopeKey != scope_.key() ||
                               cancelled_.count(request.id) != 0;
            if (stale) {
                if (laneActiveId == request.id) laneActiveId = 0;
                cancelled_.erase(request.id);
                for (auto it = activeRenewals_.begin(); it != activeRenewals_.end();) {
                    if (it->second == request.id)
                        it = activeRenewals_.erase(it);
                    else
                        ++it;
                }
            }
            return stale;
        };
        const auto snapshotCache = [&]() -> std::shared_ptr<const ScopeCache> {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = caches_.find(request.scopeKey);
            return it == caches_.end() ? nullptr : it->second;
        };
        // Atomically copy-on-write mutates the latest per-scope snapshot under
        // mutex_ so concurrent completions on the fast and background lanes
        // never clobber each other's writes.
        const auto mutateCache = [&](auto&& fn) -> bool {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                if (laneActiveId == request.id) laneActiveId = 0;
                cancelled_.erase(request.id);
                return false;
            }
            const auto it = caches_.find(request.scopeKey);
            auto next = std::make_shared<ScopeCache>(
                (it != caches_.end() && it->second) ? *it->second : ScopeCache{});
            fn(*next);
            caches_[request.scopeKey] = std::move(next);
            return true;
        };
        const auto dropContinueItem = [&](const std::string& itemId) {
            if (itemId.empty()) return false;
            bool removed = false;
            const bool ok = mutateCache([&](ScopeCache& next) {
                if (!next.haveHome) return;
                for (HomeSection& sec : next.home.sections) {
                    if (sec.sectionType == "continue_watching" || sec.id == "home.continue" ||
                        sec.id == "continue_watching" || sec.sectionType == "returning_shows" ||
                        sec.id == "home.ondeck" || sec.id == "home.up_next") {
                        const auto before = sec.items.size();
                        sec.items.erase(
                            std::remove_if(sec.items.begin(), sec.items.end(),
                                           [&](const TitleCard& c) {
                                               return c.contentId == itemId ||
                                                      c.playContentId == itemId;
                                           }),
                            sec.items.end());
                        if (sec.items.size() != before) removed = true;
                    }
                }
            });
            return ok && removed;
        };
        const auto enqueueHomeRefreshLocked = [&](int retries) {
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || pending_.size() >= kMaxPending) {
                return;
            }
            for (Request& q : pending_) {
                if (q.kind == CatalogueRequestKind::Home) {
                    if (retries > q.retriesRemaining) q.retriesRemaining = retries;
                    return;
                }
            }
            Request refresh;
            refresh.id = nextRequestId_++;
            refresh.generation = generation_;
            refresh.kind = CatalogueRequestKind::Home;
            refresh.scopeKey = scope_.key();
            refresh.retriesRemaining = retries;
            pending_.push_back(std::move(refresh));
        };
        const auto enqueueContinueRefreshLocked = [&](int retries) {
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || pending_.size() >= kMaxPending) {
                return;
            }
            for (Request& q : pending_) {
                if (q.kind == CatalogueRequestKind::ContinueWatching) {
                    if (retries > q.retriesRemaining) q.retriesRemaining = retries;
                    return;
                }
            }
            Request refresh;
            refresh.id = nextRequestId_++;
            refresh.generation = generation_;
            refresh.kind = CatalogueRequestKind::ContinueWatching;
            refresh.scopeKey = scope_.key();
            refresh.retriesRemaining = retries;
            pending_.push_back(std::move(refresh));
        };

        // Single-flight capability negotiation across both lanes: one bounded
        // GET /api/v2/playback/capabilities per applied session generation/scope.
        {
            bool doNegotiate = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (capNegotiatedGen_ != request.generation ||
                    capNegotiatedScope_ != request.scopeKey) {
                    if (!capNegotiating_) {
                        capNegotiating_ = true;
                        doNegotiate = true;
                    } else if (request.kind == CatalogueRequestKind::DirectPlay) {
                        cv_.wait(lock, [&] {
                            return !capNegotiating_ || shuttingDown_ ||
                                   request.generation != generation_ ||
                                   request.scopeKey != scope_.key() ||
                                   cancelled_.count(request.id) != 0;
                        });
                        if (shuttingDown_ || request.generation != generation_ ||
                            request.scopeKey != scope_.key() ||
                            cancelled_.count(request.id) != 0) {
                            if (laneActiveId == request.id) laneActiveId = 0;
                            cancelled_.erase(request.id);
                            continue;
                        }
                        session = session_;
                    }
                }
            }
            if (doNegotiate) {
                bool ok = session.refreshCapabilities(cancel);
                if (!ok && session.capabilitiesTransientFailure() && !cancel.stop_requested() &&
                    !isStale()) {
                    for (int slice = 0; slice < 8 && !cancel.stop_requested() && !isStale(); ++slice) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    if (!cancel.stop_requested() && !isStale()) {
                        ok = session.refreshCapabilities(cancel);
                    }
                }
                const bool transient = !ok && session.capabilitiesTransientFailure();
                const bool supported = ok && session.capabilities().supportsDirectPlayGrants();
                std::string capReason = session.redacted(session.status().reason);
                if (ok && !supported) {
                    capReason = "direct_play_grants_not_advertised";
                }
                bool staleAfter = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    capNegotiating_ = false;
                    staleAfter = shuttingDown_ || request.generation != generation_ ||
                                 request.scopeKey != scope_.key() ||
                                 cancelled_.count(request.id) != 0;
                    if (!staleAfter) {
                        session_ = session;
                        capabilities_ =
                            std::make_shared<const PlaybackCapabilities>(session.capabilities());
                        capabilitiesKnown_ = !transient;
                        status_.capabilitiesKnown = !transient;
                        status_.directPlaySupported = supported;
                        status_.capabilitiesReason = std::move(capReason);
                        if (!transient) {
                            capNegotiatedGen_ = request.generation;
                            capNegotiatedScope_ = request.scopeKey;
                        }
                        revision_.fetch_add(1);
                    } else {
                        if (laneActiveId == request.id) laneActiveId = 0;
                        cancelled_.erase(request.id);
                    }
                }
                cv_.notify_all();
                if (staleAfter) continue;
            }
        }

        if (request.kind == CatalogueRequestKind::DirectPlay) {
            DirectPlayClient client(session.transport(), session);
            DirectPlayResult playResult;
            DirectPlayReason invalidReason = DirectPlayReason::Unknown;
            switch (request.grantKind) {
                case Request::GrantKind::Auto:
                    playResult = client.issueAuto(request.itemId, cancel);
                    break;
                case Request::GrantKind::Explicit:
                    playResult = client.issueExplicit(request.itemId, request.fileId, cancel);
                    break;
                case Request::GrantKind::ExactPinned:
                    playResult = client.issueExactPinned(
                        request.itemId, request.editionId, request.representationId,
                        request.byteLength, request.strongEtag, cancel);
                    break;
                case Request::GrantKind::Renew:
                    if (!request.renewBase) {
                        playResult.ok = false;
                        playResult.error = DirectPlayErrorKind::InvalidRequest;
                        playResult.reason = DirectPlayReason::InvalidRequest;
                        playResult.detail = "renewal request has no base grant";
                    } else {
                        playResult = client.renew(*request.renewBase, cancel);
                    }
                    break;
                case Request::GrantKind::None:
                    invalidReason = DirectPlayReason::InvalidRequest;
                    playResult.ok = false;
                    playResult.error = DirectPlayErrorKind::InvalidRequest;
                    playResult.reason = invalidReason;
                    playResult.detail = "unknown direct-play request";
                    break;
            }
            if (isStale()) continue;
            // Revoked / 401 direct-play responses expire the credential so
            // subsequent retries stop sending a dead token (F005).
            const bool authRejected =
                playResult.httpStatus == 401 ||
                playResult.error == DirectPlayErrorKind::CredentialExpired ||
                playResult.reason == DirectPlayReason::AuthRequired ||
                playResult.reason == DirectPlayReason::AuthRevoked;
            if (authRejected) session.expire();
            CatalogueResult result =
                directPlayResult(request, playResult, session, request.generation);
            std::lock_guard<std::mutex> lock(mutex_);
            if (authRejected && !shuttingDown_ && request.generation == generation_ &&
                request.scopeKey == scope_.key()) {
                session_.expire();
            }
            laneActiveId = 0;
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                cancelled_.erase(request.id);
                for (auto it = activeRenewals_.begin(); it != activeRenewals_.end();) {
                    if (it->second == request.id)
                        it = activeRenewals_.erase(it);
                    else
                        ++it;
                }
                continue;
            }
            for (auto it = activeRenewals_.begin(); it != activeRenewals_.end();) {
                if (it->second == request.id)
                    it = activeRenewals_.erase(it);
                else
                    ++it;
            }
            revision_.fetch_add(1);
            results_.push_back(std::move(result));
            continue;
        }

        HttpResponse response;
        if (request.kind == CatalogueRequestKind::Home) {
            // Stale-while-revalidate: load the last valid on-disk Home snapshot
            // once per cold launch so Home renders in <50ms while the live
            // refresh runs right below it.
            {
                std::string cachePath;
                const auto cur = snapshotCache();
                if (!cur || !cur->haveHome) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    cachePath = homeCachePath_;
                }
                if (!cachePath.empty()) {
                    std::ifstream in(cachePath, std::ios::binary);
                    if (in) {
                        std::ostringstream buf;
                        buf << in.rdbuf();
                        const nlohmann::json doc =
                            nlohmann::json::parse(buf.str(), nullptr, false);
                        if (!doc.is_discarded() && doc.is_object() &&
                            doc.value("scopeKey", std::string()) == request.scopeKey &&
                            doc.contains("body") && doc["body"].is_string()) {
                            const Parsed<HomePage> cached =
                                parseHomePage(doc["body"].get<std::string>());
                            if (cached.ok()) {
                                const std::size_t warmCount = countHomeTitles(cached.value);
                                if (mutateCache([&](ScopeCache& next) {
                                        if (!next.haveHome) {
                                            next.home = cached.value;
                                            next.haveHome = true;
                                            next.homeCount = warmCount;
                                        }
                                    })) {
                                    CatalogueResult warmRes;
                                    warmRes.requestId = request.id;
                                    warmRes.generation = request.generation;
                                    warmRes.kind = CatalogueRequestKind::Home;
                                    warmRes.scopeKey = request.scopeKey;
                                    warmRes.home = cached.value;
                                    warmRes.count = warmCount;
                                    warmRes.state = CatalogueState::Loaded;
                                    warmRes.reasonCode = "loaded_cached";
                                    std::lock_guard<std::mutex> lock(mutex_);
                                    if (!shuttingDown_ && request.generation == generation_ &&
                                        request.scopeKey == scope_.key()) {
                                        setStatusLocked(CatalogueState::Loaded, "loaded", {},
                                                        warmCount);
                                        revision_.fetch_add(1);
                                        results_.push_back(std::move(warmRes));
                                    }
                                }
                            }
                        }
                    }
                }
            }
            bool capsKnown = false;
            HomeCapabilities caps;
            bool limitUnsupported = false;
            if (const auto cache = snapshotCache()) {
                capsKnown = cache->capabilitiesKnown;
                caps = cache->capabilities;
                limitUnsupported = cache->sectionItemLimitUnsupported;
            }
            if (!capsKnown) {
                HttpResponse capResponse =
                    session.getJson(kHomeCapabilitiesPath, {}, cancel);
                if (isStale()) continue;
                if (capResponse.status == 401 || capResponse.status == 403) {
                    // Authentication was refused before any row request; classify
                    // this as the Home result without retrying or caching.
                    response = std::move(capResponse);
                    goto finalize_response;
                }
                HomeCapabilities parsedCaps;
                bool parsedOk = false;
                if (capResponse.error == HttpError::Ok && capResponse.status == 200) {
                    const Parsed<HomeCapabilities> parsed =
                        parseHomeCapabilities(capResponse.body);
                    if (parsed.ok()) {
                        parsedCaps = parsed.value;
                        parsedOk = true;
                    }
                }
                if (parsedOk) caps = parsedCaps;
                // Remember one capability answer per scope once a server
                // answered. A transport failure/status-0 is not cached so a
                // later explicit refresh may probe again.
                if (capResponse.status > 0) {
                    if (!mutateCache([&](ScopeCache& next) {
                            next.capabilitiesKnown = true;
                            next.capabilities = parsedOk ? parsedCaps : HomeCapabilities{};
                        }))
                        continue;
                    capsKnown = true;
                }
            }
            const bool useLimit = capsKnown && caps.sectionItemLimitMax >= 20 && !limitUnsupported;
            const std::string sectionsPath =
                useLimit ? std::string(kHomeSectionsPath) + "?item_limit=20"
                         : std::string(kHomeSectionsPath);
            response = session.getJson(sectionsPath, {}, cancel);
            if (isStale()) continue;
            if (useLimit && unsupportedItemLimit(response)) {
                // Apple's 422 fallback: remember the refusal and retry exactly
                // once without item_limit.
                if (!mutateCache([](ScopeCache& next) {
                        next.sectionItemLimitUnsupported = true;
                    }))
                    continue;
                response = session.getJson(kHomeSectionsPath, {}, cancel);
                if (isStale()) continue;
            }
            // Retry transient cold-start 503s (e.g. catalogue_deadline on
            // first boot) with bounded cancellable backoff so Home recovers
            // automatically instead of sticking on offline (http_503).
            for (int retry = 0; retry < 2 && response.status == 503 && !isStale(); ++retry) {
                for (int slice = 0; slice < 16 && !cancel.stop_requested() && !isStale(); ++slice) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (cancel.stop_requested() || isStale()) break;
                response = session.getJson(useLimit && !limitUnsupported ? sectionsPath
                                                                       : std::string(kHomeSectionsPath),
                                           {}, cancel);
            }
            if (isStale()) continue;
        } else if (request.kind == CatalogueRequestKind::Seasons) {
            const std::string path = std::string(kSeriesPrefix) +
                                     pathSegment(request.contentId) + "/seasons";
            response = session.getJson(path, {}, cancel);
            if (isStale()) continue;
        } else if (request.kind == CatalogueRequestKind::Episodes) {
            const std::string path = std::string(kSeriesPrefix) +
                                     pathSegment(request.contentId) + "/seasons/" +
                                     std::to_string(request.seasonNumber) + "/episodes";
            response = session.getJson(path, {}, cancel);
            if (isStale()) continue;
        } else if (request.kind == CatalogueRequestKind::Search) {
            const std::string path = std::string(kCatalogSearchPath) + "?q=" +
                                     pathSegment(request.contentId) + "&limit=24";
            response = session.getJson(path, {}, cancel);
            if (isStale()) continue;
        } else if (request.kind == CatalogueRequestKind::Libraries ||
                   request.kind == CatalogueRequestKind::LibrarySections ||
                   request.kind == CatalogueRequestKind::ServerCollections ||
                   request.kind == CatalogueRequestKind::PersonalCollections ||
                   request.kind == CatalogueRequestKind::CollectionItems) {
            std::map<std::string, std::string> extraHeaders;
            const bool needsProfile =
                request.kind == CatalogueRequestKind::ServerCollections ||
                request.kind == CatalogueRequestKind::PersonalCollections ||
                request.kind == CatalogueRequestKind::CollectionItems;
            if (needsProfile && session.settings().profileId.empty()) {
                if (profileGeneration != request.generation ||
                    profileScope != request.scopeKey) {
                    discoveredProfileId.clear();
                    const HttpResponse profResp =
                        session.getJson("/api/v2/profiles", {}, cancel);
                    if (isStale()) continue;
                    if (profResp.error == HttpError::Ok && profResp.status == 200) {
                        const nlohmann::json doc =
                            nlohmann::json::parse(profResp.body, nullptr, false);
                        if (!doc.is_discarded() && doc.is_object() &&
                            doc.contains("items") && doc["items"].is_array() &&
                            !doc["items"].empty() && doc["items"][0].is_object() &&
                            doc["items"][0].contains("id")) {
                            const auto& pid = doc["items"][0]["id"];
                            if (pid.is_string())
                                discoveredProfileId = pid.get<std::string>();
                            else if (pid.is_number_integer())
                                discoveredProfileId = std::to_string(pid.get<int64_t>());
                        }
                    }
                    profileGeneration = request.generation;
                    profileScope = request.scopeKey;
                }
                if (!discoveredProfileId.empty())
                    extraHeaders["X-Profile-Id"] = discoveredProfileId;
            }
            std::string path;
            if (request.kind == CatalogueRequestKind::Libraries) {
                path = "/api/v2/user/libraries";
            } else if (request.kind == CatalogueRequestKind::LibrarySections) {
                path = "/api/v2/library/" + pathSegment(request.contentId) +
                       "/sections?item_limit=20";
            } else if (request.kind == CatalogueRequestKind::ServerCollections) {
                path = "/api/v2/collections/server";
            } else if (request.kind == CatalogueRequestKind::PersonalCollections) {
                path = "/api/v2/collections";
            } else {
                if (!request.personalCollection && !request.libraryId.empty()) {
                    path = "/api/v2/library/" + pathSegment(request.libraryId) + "/collections/" +
                           pathSegment(request.contentId) + "/items?limit=40&source=server";
                } else {
                    path = "/api/v2/collections/" + pathSegment(request.contentId) +
                           "/items?limit=40";
                }
            }
            response = session.getJson(path, extraHeaders, cancel);
            if (isStale()) continue;
            CatalogueResult result;
            result.requestId = request.id;
            result.generation = request.generation;
            result.kind = request.kind;
            result.scopeKey = request.scopeKey;
            result.contentId = request.contentId;
            if (response.status == 401 || response.status == 403) {
                result.state = CatalogueState::Unauthorized;
                result.reasonCode = "http_" + std::to_string(response.status);
                result.reason = session.redacted(refusalReason(response, session));
            } else if (response.error != HttpError::Ok || response.status != 200) {
                result.state = CatalogueState::Offline;
                result.reasonCode = response.status > 0
                                        ? ("http_" + std::to_string(response.status))
                                        : httpErrorName(response.error);
                result.reason = session.redacted(refusalReason(response, session));
            } else {
                bool parsedOk = false;
                if (request.kind == CatalogueRequestKind::Libraries) {
                    auto p = parseUserLibraries(response.body);
                    if (p.ok()) {
                        result.count = p.value.size();
                        parsedOk = true;
                        if (!mutateCache([&](ScopeCache& next) {
                                next.libraries = p.value;
                                next.haveLibraries = true;
                            }))
                            continue;
                        // Chain section fetches for each non-empty library.
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (!shuttingDown_ && request.generation == generation_ &&
                                request.scopeKey == scope_.key()) {
                                for (const UserLibrary& lib : p.value) {
                                    if (lib.id.empty() || pending_.size() >= kMaxPending) continue;
                                    const bool alreadyQueued = std::any_of(
                                        pending_.begin(), pending_.end(), [&](const Request& q) {
                                            return q.kind == CatalogueRequestKind::LibrarySections &&
                                                   q.contentId == lib.id;
                                        });
                                    if (alreadyQueued) continue;
                                    Request secReq;
                                    secReq.id = nextRequestId_++;
                                    secReq.generation = generation_;
                                    secReq.kind = CatalogueRequestKind::LibrarySections;
                                    secReq.scopeKey = request.scopeKey;
                                    secReq.contentId = lib.id;
                                    pending_.push_back(std::move(secReq));
                                }
                            }
                        }
                        cv_.notify_all();
                    } else {
                        result.reason = session.redacted(p.detail);
                    }
                } else if (request.kind == CatalogueRequestKind::LibrarySections) {
                    auto p = parseHomePage(response.body);
                    if (p.ok()) {
                        result.count = countHomeTitles(p.value);
                        parsedOk = true;
                        if (!mutateCache([&](ScopeCache& next) {
                                next.librarySections[request.contentId] = p.value;
                            }))
                            continue;
                    } else {
                        result.reason = session.redacted(p.detail);
                    }
                } else if (request.kind == CatalogueRequestKind::ServerCollections) {
                    auto p = parseServerCollections(response.body);
                    if (p.ok()) {
                        result.count = p.value.size();
                        parsedOk = true;
                        if (!mutateCache([&](ScopeCache& next) {
                                next.serverCollections = p.value;
                                next.haveServerCollections = true;
                            }))
                            continue;
                    } else {
                        result.reason = session.redacted(p.detail);
                    }
                } else if (request.kind == CatalogueRequestKind::PersonalCollections) {
                    auto p = parsePersonalCollections(response.body);
                    if (p.ok()) {
                        result.count = p.value.size();
                        parsedOk = true;
                        if (!mutateCache([&](ScopeCache& next) {
                                next.personalCollections = p.value;
                                next.havePersonalCollections = true;
                            }))
                            continue;
                    } else {
                        result.reason = session.redacted(p.detail);
                    }
                } else {
                    auto p = parseCollectionItems(response.body);
                    if (p.ok()) {
                        result.count = p.value.size();
                        parsedOk = true;
                        if (!mutateCache([&](ScopeCache& next) {
                                next.collectionItems[request.contentId] = p.value;
                            }))
                            continue;
                    } else {
                        result.reason = session.redacted(p.detail);
                    }
                }
                if (parsedOk) {
                    result.state = CatalogueState::Loaded;
                    result.reasonCode = "loaded";
                } else {
                    result.state = CatalogueState::Offline;
                    result.reasonCode = "contract_error";
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                laneActiveId = 0;
                if (shuttingDown_ || request.generation != generation_ ||
                    request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                    cancelled_.erase(request.id);
                    continue;
                }
                revision_.fetch_add(1);
                results_.push_back(std::move(result));
            }
            continue;
        } else if (request.kind == CatalogueRequestKind::SaveAudioPref ||
                   request.kind == CatalogueRequestKind::SaveSubtitlePref ||
                   request.kind == CatalogueRequestKind::SaveProgress) {
            const std::string path =
                (request.kind == CatalogueRequestKind::SaveAudioPref
                     ? std::string("/api/v2/audio-prefs/")
                     : (request.kind == CatalogueRequestKind::SaveSubtitlePref
                            ? std::string("/api/v2/subtitle-prefs/")
                            : std::string("/api/v2/progress/"))) +
                pathSegment(request.contentId);
            response = session.sendJson("PUT", path, request.payload, cancel);
            if (isStale()) continue;
            if (response.status == 401) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!shuttingDown_ && request.generation == generation_ &&
                    request.scopeKey == scope_.key()) {
                    session_.expire();
                }
            }
            const bool progressOk = request.kind == CatalogueRequestKind::SaveProgress &&
                                    response.error == HttpError::Ok &&
                                    (response.status == 200 || response.status == 204);
            bool droppedContinue = false;
            if (progressOk && request.progressCompleted) {
                droppedContinue = dropContinueItem(request.contentId);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                laneActiveId = 0;
                cancelled_.erase(request.id);
                if (droppedContinue) revision_.fetch_add(1);
                if (progressOk &&
                    (request.progressCompleted ||
                     request.payload.find("\"refresh\":true") != std::string::npos)) {
                    enqueueContinueRefreshLocked(2);
                    enqueueHomeRefreshLocked(1);
                }
            }
            cv_.notify_all();
            continue;
        } else if (request.kind == CatalogueRequestKind::ContinueWatching) {
            response = session.getJson("/api/v2/home/sections/home.continue/items", {}, cancel);
            if (isStale()) continue;
            bool scheduleRetry = false;
            int nextRetries = 0;
            bool updated = false;
            if (response.status == 401) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!shuttingDown_ && request.generation == generation_ &&
                    request.scopeKey == scope_.key()) {
                    session_.expire();
                }
            } else if (response.error == HttpError::Ok && response.status == 200) {
                const Parsed<HomeSection> parsed = parseHomeSection(response.body);
                if (parsed.ok()) {
                    bool applied = false;
                    updated = mutateCache([&](ScopeCache& next) {
                        if (!next.haveHome) return;
                        std::set<std::string> cwIds;
                        for (const TitleCard& item : parsed.value.items) {
                            if (!item.contentId.empty()) cwIds.insert(item.contentId);
                            if (!item.playContentId.empty()) cwIds.insert(item.playContentId);
                        }
                        bool replaced = false;
                        for (HomeSection& sec : next.home.sections) {
                            if (sec.sectionType == "continue_watching" ||
                                sec.id == "home.continue" || sec.id == "continue_watching") {
                                sec = parsed.value;
                                replaced = true;
                            } else if (sec.sectionType == "returning_shows" ||
                                       sec.id == "home.ondeck" || sec.id == "home.up_next") {
                                sec.items.erase(
                                    std::remove_if(sec.items.begin(), sec.items.end(),
                                                   [&](const TitleCard& c) {
                                                       return cwIds.count(c.contentId) != 0 ||
                                                              cwIds.count(c.playContentId) != 0;
                                                   }),
                                    sec.items.end());
                            }
                        }
                        if (!replaced && !parsed.value.items.empty()) {
                            next.home.sections.insert(next.home.sections.begin(), parsed.value);
                        }
                        next.homeCount = countHomeTitles(next.home);
                        applied = true;
                    }) && applied;
                }
            } else if (response.status == 404) {
                bool removed = false;
                updated = mutateCache([&](ScopeCache& next) {
                    if (!next.haveHome) return;
                    const auto before = next.home.sections.size();
                    next.home.sections.erase(
                        std::remove_if(next.home.sections.begin(), next.home.sections.end(),
                                       [](const HomeSection& sec) {
                                           return sec.sectionType == "continue_watching" ||
                                                  sec.id == "home.continue" ||
                                                  sec.id == "continue_watching";
                                       }),
                        next.home.sections.end());
                    if (next.home.sections.size() != before) {
                        next.homeCount = countHomeTitles(next.home);
                        removed = true;
                    }
                }) && removed;
            } else if (request.retriesRemaining > 0 && response.status != 403 &&
                       response.error != HttpError::Cancelled) {
                scheduleRetry = true;
                nextRetries = request.retriesRemaining - 1;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                laneActiveId = 0;
                cancelled_.erase(request.id);
                if (updated) revision_.fetch_add(1);
            }
            if (scheduleRetry) {
                const auto delay = nextRetries >= 1 ? std::chrono::milliseconds(1000)
                                                    : std::chrono::milliseconds(2000);
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait_for(lock, delay, [&] {
                    return shuttingDown_ || request.generation != generation_ ||
                           request.scopeKey != scope_.key() || !pending_.empty();
                });
                enqueueContinueRefreshLocked(nextRetries);
            }
            continue;
        } else if (request.kind == CatalogueRequestKind::NextEpisode) {
            const std::string path =
                std::string(kItemDetailPrefix) + pathSegment(request.contentId) + "/next";
            response = session.getJson(path, {}, cancel);
            if (isStale()) continue;
            CatalogueResult result;
            result.requestId = request.id;
            result.generation = request.generation;
            result.kind = request.kind;
            result.scopeKey = request.scopeKey;
            result.contentId = request.contentId;
            if (response.error == HttpError::Ok && response.status == 200) {
                const Parsed<TitleCard> parsed = parseTitleCard(response.body);
                if (parsed.ok() && !parsed.value.contentId.empty()) {
                    result.state = CatalogueState::Loaded;
                    result.reasonCode = "loaded";
                    result.nextEpisode = parsed.value;
                    result.count = 1;
                } else {
                    result.state = CatalogueState::Offline;
                    result.reasonCode = "contract_error";
                }
            } else {
                result.state = CatalogueState::Offline;
                result.reasonCode = response.status == 404 ? "none" : "unavailable";
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                laneActiveId = 0;
                if (shuttingDown_ || request.generation != generation_ ||
                    request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                    cancelled_.erase(request.id);
                    continue;
                }
                revision_.fetch_add(1);
                results_.push_back(std::move(result));
            }
            continue;
        } else if (request.kind == CatalogueRequestKind::MarkWatched ||
                   request.kind == CatalogueRequestKind::Dismiss) {
            const bool watched = request.kind == CatalogueRequestKind::MarkWatched;
            const std::string path = (watched ? std::string("/api/v2/watched/")
                                              : std::string("/api/v2/not-interested/")) +
                                     pathSegment(request.contentId);
            response = session.sendAction(watched ? "POST" : "PUT", path, cancel);
            if (isStale()) continue;
            CatalogueResult result;
            result.requestId = request.id;
            result.generation = request.generation;
            result.kind = request.kind;
            result.scopeKey = request.scopeKey;
            result.contentId = request.contentId;
            if (response.error == HttpError::Ok &&
                (response.status == 200 || response.status == 204)) {
                result.state = CatalogueState::Loaded;
                result.reasonCode = watched ? "watched" : "dismissed";
                // For Dismiss, drop immediately (no replacement episode). For
                // MarkWatched, fetch the fresh Continue Watching row directly
                // (~50ms) so the next episode swaps in atomically without
                // shifting focus away to the neighbour card.
                if (!watched) (void)dropContinueItem(request.contentId);
                std::lock_guard<std::mutex> lock(mutex_);
                if (cancelled_.count(request.id) == 0) {
                    enqueueContinueRefreshLocked(2);
                    enqueueHomeRefreshLocked(1);
                }
            } else {
                result.state =
                    (response.status == 401 || response.status == 403)
                        ? CatalogueState::Unauthorized
                        : CatalogueState::Offline;
                result.reasonCode =
                    response.status > 0 ? ("http_" + std::to_string(response.status))
                                        : "transport";
                result.reason = session.redacted(response.detail);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                laneActiveId = 0;
                if (shuttingDown_ || request.generation != generation_ ||
                    request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                    cancelled_.erase(request.id);
                    continue;
                }
                revision_.fetch_add(1);
                results_.push_back(std::move(result));
            }
            cv_.notify_all();
            continue;
        } else if (request.kind == CatalogueRequestKind::LiveVersions) {
            const std::string path = std::string(kItemDetailPrefix) +
                                     pathSegment(request.contentId) + "/versions?live=1";
            response = session.getJson(path, {}, cancel);
            if (isStale()) continue;
        } else {
            const std::string path = std::string(kItemDetailPrefix) + pathSegment(request.contentId);
            response = session.getJson(path, {}, cancel);
            if (isStale()) continue;
        }
    finalize_response:
        if (isStale()) continue;
        // JSON parsing and classification happen here, outside mutex_, so the
        // frame thread's status/cache reads never wait on a document parse.
        CatalogueResult result = classify(request, response, session);

        if (result.state == CatalogueState::Loaded && request.kind == CatalogueRequestKind::Home) {
            // Persist raw listing JSON atomically for instant next launch.
            std::string cachePath;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                cachePath = homeCachePath_;
            }
            if (!cachePath.empty() && !response.body.empty()) {
                const std::string tmpPath = cachePath + ".tmp";
                std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
                if (out) {
                    out << nlohmann::json{{"scopeKey", request.scopeKey},
                                          {"body", response.body}}
                               .dump();
                    out.close();
                    if (out) std::rename(tmpPath.c_str(), cachePath.c_str());
                }
            }
        }

        bool homeLoaded = false;
        bool homeFailed = false;
        bool wakeWorkers = false;
        bool scheduleHomeRetry = false;
        int nextHomeRetries = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            laneActiveId = 0;
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                cancelled_.erase(request.id);
                continue;
            }
            const auto existingIt = caches_.find(request.scopeKey);
            auto next = std::make_shared<ScopeCache>(
                (existingIt != caches_.end() && existingIt->second) ? *existingIt->second
                                                                    : ScopeCache{});
            std::size_t failureCount = 0;
            if (result.state == CatalogueState::Loaded) {
                if (request.kind == CatalogueRequestKind::Home) {
                    next->home = result.home;
                    next->haveHome = true;
                    next->homeCount = result.count;
                    homeLoaded = true;
                } else if (request.kind == CatalogueRequestKind::Seasons) {
                    next->seasons[request.contentId] = result.children;
                    // Prefetch the first non-specials season's episodes immediately
                    // so the show page opens straight onto a populated episode shelf.
                    if (!result.children.empty()) {
                        int firstSeason = result.children.front().seasonNumber;
                        for (const SeriesChild& s : result.children) {
                            if (!s.isSpecials && s.seasonNumber > 0) {
                                firstSeason = s.seasonNumber;
                                break;
                            }
                        }
                        if (firstSeason >= 0 &&
                            !next->episodes.count({request.contentId, firstSeason})) {
                            const bool alreadyQueued = std::any_of(
                                pending_.begin(), pending_.end(), [&](const Request& q) {
                                    return q.kind == CatalogueRequestKind::Episodes &&
                                           q.contentId == request.contentId &&
                                           q.seasonNumber == firstSeason;
                                });
                            if (!alreadyQueued && pending_.size() < kMaxPending) {
                                Request prefetch;
                                prefetch.id = nextRequestId_++;
                                prefetch.generation = generation_;
                                prefetch.kind = CatalogueRequestKind::Episodes;
                                prefetch.scopeKey = request.scopeKey;
                                prefetch.contentId = request.contentId;
                                prefetch.seasonNumber = firstSeason;
                                pending_.push_back(std::move(prefetch));
                                wakeWorkers = true;
                            }
                        }
                    }
                } else if (request.kind == CatalogueRequestKind::Episodes) {
                    next->episodes[{request.contentId, request.seasonNumber}] = result.children;
                } else if (request.kind == CatalogueRequestKind::Search) {
                    // Live search results are delivered directly via poll().
                } else if (request.kind == CatalogueRequestKind::LiveVersions) {
                    auto it = next->details.find(request.contentId);
                    if (it != next->details.end()) {
                        if (!result.detail.versions.empty())
                            it->second.versions = result.detail.versions;
                    } else {
                        next->details[request.contentId] = result.detail;
                    }
                    next->liveVersionsLoaded.insert(request.contentId);
                } else {
                    next->details[request.contentId] = result.detail;
                }
            } else if (request.kind == CatalogueRequestKind::Home) {
                homeFailed = true;
                failureCount = next->haveHome ? next->homeCount : 0;
            }
            caches_[request.scopeKey] = std::move(next);
            if (homeLoaded) {
                setStatusLocked(CatalogueState::Loaded, "loaded", {}, result.count);
            } else if (homeFailed) {
                if (result.state == CatalogueState::Offline && request.retriesRemaining > 0) {
                    scheduleHomeRetry = true;
                    nextHomeRetries = request.retriesRemaining - 1;
                }
                setStatusLocked(result.state, result.reasonCode, result.reason, failureCount);
            }
            revision_.fetch_add(1);
            results_.push_back(std::move(result));
        }
        if (wakeWorkers) cv_.notify_all();
        if (scheduleHomeRetry) {
            const auto delay = nextHomeRetries >= 1 ? std::chrono::milliseconds(1500)
                                                    : std::chrono::milliseconds(3000);
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, delay, [&] {
                return shuttingDown_ || request.generation != generation_ ||
                       request.scopeKey != scope_.key() || !pending_.empty();
            });
            enqueueHomeRefreshLocked(nextHomeRetries);
        }
    }
}

} // namespace ether
