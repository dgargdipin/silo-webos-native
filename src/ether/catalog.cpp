#include "ether/catalog.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <utility>

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "player/artifact_hash.hpp"

namespace ether {
namespace {

constexpr const char* kHomeSectionsPath = "/api/v2/home/sections";       // api.md §5.2
constexpr const char* kHomeCapabilitiesPath = "/api/v2/home/capabilities"; // api.md §5.1
constexpr const char* kItemDetailPrefix = "/api/v2/catalog/items/";     // api.md §5.3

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

CatalogueScope catalogueScopeFor(const EtherSettings& settings) {
    const SettingsCheck check = checkSettings(settings);
    if (!check.ok) return CatalogueScope::localOnlyScope();
    CatalogueScope scope;
    scope.serverId = settings.serverId.empty() ? check.normalizedBaseUrl : settings.serverId;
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

CatalogueService::CatalogueService() : thread_([this] { run(); }) {
    status_.state = CatalogueState::Unconfigured;
    status_.reasonCode = "unconfigured";
    status_.reason = checkSettings(EtherSettings{}).reason;
    status_.scope = scope_;
}

CatalogueService::~CatalogueService() {
    requestStop();
    if (thread_.joinable()) thread_.join();
}

void CatalogueService::requestStop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shuttingDown_ = true;
        activeStop_.request_stop();
        pending_.clear();
        results_.clear();
    }
    cv_.notify_all();
}

bool CatalogueService::joinIfStopped() {
    if (!exited_.load()) return false;
    if (thread_.joinable()) thread_.join();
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
        pending_.clear();
        cancelled_.clear();
        results_.clear();
        activeRenewals_.clear();
        capabilities_.reset();
        capabilitiesKnown_ = false;
        session_ = std::move(session);
        scope_ = nextScope;
        status_.capabilitiesKnown = false;
        status_.directPlaySupported = false;
        // A same-scope settings change (e.g. a new token) discards what the old
        // credential fetched; switching away leaves the old scope's bucket
        // intact under its own key.
        if (sameScope) caches_.erase(scope_.key());
        if (!check.ok) {
            setStatusLocked(CatalogueState::Unconfigured, "unconfigured", check.reason, 0);
        } else if (session_.status().state == SessionState::Expired) {
            setStatusLocked(CatalogueState::Unauthorized, "credential_expired",
                            session_.status().reason, 0);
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

CatalogueScope CatalogueService::scope() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return scope_;
}

CatalogueStatus CatalogueService::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

std::optional<HomePage> CatalogueService::cachedHome() const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache || !cache->haveHome) return std::nullopt;
    return cache->home; // copied outside the lock
}

std::optional<ItemDetail> CatalogueService::cachedDetail(const std::string& contentId) const {
    std::shared_ptr<const ScopeCache> cache;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = caches_.find(scope_.key());
        if (it != caches_.end()) cache = it->second;
    }
    if (!cache) return std::nullopt;
    const auto it = cache->details.find(contentId);
    if (it == cache->details.end()) return std::nullopt;
    return it->second; // copied outside the lock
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
    if (session_.status().state == SessionState::Expired) return 0;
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

std::uint64_t CatalogueService::enqueueGrantLocked(Request request) {
    if (session_.status().state == SessionState::Expired) return 0;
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
        if (session_.status().state == SessionState::Expired) return 0;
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
    }
    cv_.notify_all();
}

std::optional<CatalogueResult> CatalogueService::poll() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (results_.empty()) return std::nullopt;
    CatalogueResult result = std::move(results_.front());
    results_.pop_front();
    if (result.directPlayOk && result.generation == generation_ &&
        session_.status().state == SessionState::Expired) {
        // The worker can finish a grant before the frame sees it, then learn
        // about revocation on another request. Settle the undispatched grant
        // as a local refusal without exposing its signed capability.
        CatalogueResult blocked;
        blocked.requestId = result.requestId;
        blocked.generation = result.generation;
        blocked.kind = result.kind;
        blocked.scopeKey = std::move(result.scopeKey);
        blocked.directPlayError = DirectPlayErrorKind::CredentialExpired;
        blocked.directPlayReason = DirectPlayReason::AuthRequired;
        blocked.directPlayReasonCode = "AUTH_REQUIRED";
        blocked.directPlayDetail = session_.status().reason;
        blocked.directPlayAttempt = result.directPlayAttempt;
        blocked.directPlayOldGeneration = result.directPlayOldGeneration;
        return blocked;
    }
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

    if (response.status == 0 && response.problem == ProblemFamily::Unauthorized &&
        session.status().state == SessionState::Expired) {
        out.state = CatalogueState::Unauthorized;
        out.reasonCode = "credential_expired";
        out.reason = session.redacted(response.detail);
        return out;
    }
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
    const Parsed<ItemDetail> parsed = parseItemDetail(response.body);
    if (!parsed.ok()) {
        out.state = CatalogueState::Offline;
        out.reasonCode = std::string("contract_") + contractErrorName(parsed.error);
        out.reason = session.redacted("catalogue document refused: " +
                                      std::string(contractErrorName(parsed.error)) + ": " +
                                      parsed.detail);
        return out;
    }
    out.detail = parsed.value;
    out.count = out.detail.versions.size();
    out.state = CatalogueState::Loaded;
    out.reasonCode = "loaded";
    return out;
}

void CatalogueService::run() {
    // Worker-local capability negotiation fence: one playback/capabilities
    // exchange per applied session generation/scope, never on the frame thread.
    uint64_t negotiatedGeneration = 0;
    std::string negotiatedScope;
    for (;;) {
        Request request;
        EtherSession session;
        std::stop_token cancel;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return shuttingDown_ || !pending_.empty(); });
            if (pending_.empty()) {
                // Shutting down and drained: publish completion before exiting.
                exited_.store(true);
                return;
            }
            request = std::move(pending_.front());
            pending_.pop_front();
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
            activeStop_ = std::stop_source{};
            cancel = activeStop_.get_token();
            activeRequestId_ = request.id;
            session = session_;
        }

        const auto isStale = [&]() {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool stale = shuttingDown_ || request.generation != generation_ ||
                               request.scopeKey != scope_.key() ||
                               cancelled_.count(request.id) != 0;
            if (stale) {
                if (activeRequestId_ == request.id) activeRequestId_ = 0;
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
        // Installs a copy-on-write cache snapshot only if this request is still
        // the current generation/scope and was not cancelled.
        const auto installCache = [&](std::shared_ptr<const ScopeCache> next) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                if (activeRequestId_ == request.id) activeRequestId_ = 0;
                cancelled_.erase(request.id);
                return false;
            }
            caches_[request.scopeKey] = std::move(next);
            return true;
        };

        // Capability negotiation: one bounded GET /api/v2/playback/capabilities
        // per applied session generation/scope. Failure (legacy server, 404,
        // missing/unknown grant revision, transport error) leaves the session
        // catalogue-only and never probes playback/start.
        if (negotiatedGeneration != request.generation ||
            negotiatedScope != request.scopeKey) {
            const bool ok = session.refreshCapabilities(cancel);
            if (isStale()) continue;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!shuttingDown_ && request.generation == generation_ &&
                    request.scopeKey == scope_.key()) {
                    session_ = session;
                    capabilities_ =
                        std::make_shared<const PlaybackCapabilities>(session.capabilities());
                    capabilitiesKnown_ = true;
                    status_.capabilitiesKnown = true;
                    status_.directPlaySupported =
                        ok && session.capabilities().supportsDirectPlayGrants();
                    revision_.fetch_add(1);
                }
            }
            negotiatedGeneration = request.generation;
            negotiatedScope = request.scopeKey;
        }

        if (request.kind == CatalogueRequestKind::DirectPlay) {
            const bool wasExpired = session.status().state == SessionState::Expired;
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
            CatalogueResult result =
                directPlayResult(request, playResult, session, request.generation);
            std::lock_guard<std::mutex> lock(mutex_);
            activeRequestId_ = 0;
            const bool cancelled = cancelled_.erase(request.id) != 0;
            for (auto it = activeRenewals_.begin(); it != activeRenewals_.end();) {
                if (it->second == request.id)
                    it = activeRenewals_.erase(it);
                else
                    ++it;
            }
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key())
                continue;
            const bool credentialWithdrawn =
                !wasExpired && session.status().state == SessionState::Expired;
            if (credentialWithdrawn) {
                // Commit the worker's credential transition for this scope
                // and generation, not the playback intent. Already queued
                // requests finish locally under this now-expired session.
                session_ = std::move(session);
                capabilities_.reset();
                status_.directPlaySupported = false;
                setStatusLocked(CatalogueState::Unauthorized, result.directPlayReasonCode,
                                result.directPlayDetail, status_.count);
            }
            if (credentialWithdrawn || !cancelled) revision_.fetch_add(1);
            if (!cancelled) results_.push_back(std::move(result));
            continue;
        }

        HttpResponse response;
        if (request.kind == CatalogueRequestKind::Home) {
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
                if (capResponse.status == 401 || capResponse.status == 403 ||
                    capResponse.problem == ProblemFamily::Unauthorized) {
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
                    const auto old = snapshotCache();
                    auto next = std::make_shared<ScopeCache>(old ? *old : ScopeCache{});
                    next->capabilitiesKnown = true;
                    next->capabilities = parsedOk ? parsedCaps : HomeCapabilities{};
                    if (!installCache(std::move(next))) continue;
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
                const auto old = snapshotCache();
                auto next = std::make_shared<ScopeCache>(old ? *old : ScopeCache{});
                next->sectionItemLimitUnsupported = true;
                if (!installCache(std::move(next))) continue;
                response = session.getJson(kHomeSectionsPath, {}, cancel);
                if (isStale()) continue;
            }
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

        const auto old = snapshotCache();
        auto next = std::make_shared<ScopeCache>(old ? *old : ScopeCache{});
        bool homeLoaded = false;
        bool homeFailed = false;
        std::size_t failureCount = 0;
        if (result.state == CatalogueState::Loaded) {
            if (request.kind == CatalogueRequestKind::Home) {
                next->home = result.home;
                next->haveHome = true;
                next->homeCount = result.count;
                homeLoaded = true;
            } else {
                next->details[request.contentId] = result.detail;
            }
        } else if (request.kind == CatalogueRequestKind::Home) {
            homeFailed = true;
            failureCount = next->haveHome ? next->homeCount : 0;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            activeRequestId_ = 0;
            if (shuttingDown_ || request.generation != generation_ ||
                request.scopeKey != scope_.key() || cancelled_.count(request.id) != 0) {
                cancelled_.erase(request.id);
                continue;
            }
            caches_[request.scopeKey] = std::move(next);
            if (homeLoaded) {
                setStatusLocked(CatalogueState::Loaded, "loaded", {}, result.count);
            } else if (homeFailed && (result.reasonCode != "credential_expired" ||
                                      status_.state != CatalogueState::Unauthorized)) {
                setStatusLocked(result.state, result.reasonCode, result.reason, failureCount);
            }
            revision_.fetch_add(1);
            results_.push_back(std::move(result));
        }
    }
}

} // namespace ether
