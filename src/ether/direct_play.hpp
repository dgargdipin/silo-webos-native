#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "ether/contract.hpp"
#include "ether/session.hpp"
#include "media/direct_play_binding.hpp"

// Frozen Ether direct-play grant v1 contract (endtoend-rulings.md §1):
//
//   POST /api/v2/direct-play/grants          (issue, 201 Created)
//   POST /api/v2/direct-play/grants/renew    (renew, 200 OK)
//
// This layer is deliberately separate from playback/start and playback/stop:
// it builds/parses the frozen wire shapes and issues grants through the
// injectable transport. It never calls playback/start, playback/stop, stream
// routes or any cleanup/write route, and it never falls back to a managed
// playback session when the capabilities do not advertise grant v1.
namespace ether {

inline constexpr int kDirectPlayGrantRevision = 1;
inline constexpr const char* kDirectPlayGrantsFeature = "ether_direct_play_grants_v1";
inline constexpr const char* kDirectPlayGrantsPath = "/api/v2/direct-play/grants";
inline constexpr const char* kDirectPlayRenewPath = "/api/v2/direct-play/grants/renew";

// --- Request builders -------------------------------------------------------

enum class DirectPlayRequestError {
    Ok,
    MissingField,
    InvalidSelection,
    AmbiguousSelection,
    InvalidByteLength,
    InvalidStrongEtag,
    InvalidContentEncoding,
    UnsupportedRevision,
};

const char* directPlayRequestErrorName(DirectPlayRequestError error);

struct DirectPlayRequestBody {
    DirectPlayRequestError error = DirectPlayRequestError::Ok;
    std::string detail;
    std::string body; // compact JSON on success; empty on refusal

    bool ok() const { return error == DirectPlayRequestError::Ok; }
    explicit operator bool() const { return ok(); }
};

// The three frozen issue shapes all select through `selection`:
//   auto:                  selection="auto", no selector fields
//   explicit file offer:   selection="explicit", file_id only
//   exact retry/resume:    selection="explicit", edition_id + representation_id
//                          + byte_length + strong_etag (never file_id)
struct DirectPlayGrantRequest {
    std::string itemId;
    std::string selection; // "auto" or "explicit"
    std::string fileId;    // explicit current scoped source-offer selector
    std::string editionId; // exact pinned retry/resume selector
    std::string representationId;
    int64_t byteLength = 0;
    std::string strongEtag;
};

DirectPlayRequestBody buildGrantRequest(const std::string& installationId,
                                        const DirectPlayGrantRequest& request);
DirectPlayRequestBody buildAutoGrantRequest(const std::string& installationId,
                                            const std::string& itemId);
DirectPlayRequestBody buildExplicitFileGrantRequest(const std::string& installationId,
                                                    const std::string& itemId,
                                                    const std::string& fileId);
DirectPlayRequestBody buildExactPinnedGrantRequest(const std::string& installationId,
                                                   const std::string& itemId,
                                                   const std::string& editionId,
                                                   const std::string& representationId,
                                                   int64_t byteLength,
                                                   const std::string& strongEtag);

// True for an Auto/placeholder slot that must never be presented or sent as a
// concrete explicit file offer (empty, "auto", "automatic", "placeholder" and
// "auto:*"/"auto-*" sentinels). Case-insensitive, surrounding whitespace ignored.
bool isAutoPlaceholderFileId(std::string_view fileId);
// True only for a concrete explicit selector: non-empty and not a placeholder.
inline bool isExplicitFileOffer(std::string_view fileId) {
    return !fileId.empty() && !isAutoPlaceholderFileId(fileId);
}

// --- Grant response ---------------------------------------------------------

struct DirectPlayGrant {
    int revision = 0; // always 1 when parsed
    std::string grantId;
    std::string kind; // "direct_original"
    std::string selection; // "auto" or "explicit"
    std::string itemId;
    std::string editionId;
    std::string representationId;
    int64_t byteLength = 0;
    std::string strongEtag; // exact quoted strong entity-tag, including quotes
    std::string contentEncoding; // "identity"
    std::string mediaUrl;
    std::string expiresAt; // RFC 3339 UTC
    std::string serverTime; // RFC 3339 UTC
    std::string renewalHandle;
};

DirectPlayRequestBody buildRenewGrantRequest(const std::string& installationId,
                                             const DirectPlayGrant& grant);

enum class DirectPlayParseError {
    Ok,
    Malformed,
    MissingField,
    WrongType,
    UnsupportedVersion,
    InvalidGrantKind,
    InvalidSelection,
    InvalidByteLength,
    InvalidStrongEtag,
    InvalidContentEncoding,
    InvalidMediaUrl,
    InvalidTimestamp,
    InvalidRenewalHandle,
    InvalidReason,
    InvalidProblem,
};

const char* directPlayParseErrorName(DirectPlayParseError error);

template <typename T>
struct DirectPlayParsed {
    DirectPlayParseError error = DirectPlayParseError::Ok;
    std::string detail;
    T value{};

    bool ok() const { return error == DirectPlayParseError::Ok; }
    explicit operator bool() const { return ok(); }
};

// Strict parser for the complete 201/200 grant response body.
DirectPlayParsed<DirectPlayGrant> parseDirectPlayGrant(const std::string& body);
DirectPlayParsed<DirectPlayGrant> parseDirectPlayGrantResponse(const std::string& body);

// --- Problems and frozen reason classification ------------------------------

enum class DirectPlayReason {
    Unknown,
    InvalidRequest,
    UnsupportedRevision,
    InvalidSelection,
    AuthRequired,
    AuthRevoked,
    DirectPlayForbidden,
    ScopeMismatch,
    ItemNotFound,
    OfferNotFound,
    GrantNotFound,
    InstallationChanged,
    EditionUnavailable,
    EditionChanged,
    RepresentationChanged,
    GrantSuperseded,
    OfferExpired,
    RenewalExpired,
    GrantRevoked,
    ValidatorChanged,
    LengthChanged,
    DirectOriginalUnavailable,
    ImmutableBindingUnavailable,
    StrongEtagRequired,
    LengthRequired,
    IdentityEncodingRequired,
    RangeUnsupported,
    UntrustedOrigin,
    RateLimited,
    OriginInvalidResponse,
    ProviderUnavailable,
    DirectPlayUnavailable,
    ResolutionTimeout,
};

// Stable uppercase wire string (e.g. "STRONG_ETAG_REQUIRED"); "UNKNOWN" for
// DirectPlayReason::Unknown.
const char* directPlayReasonName(DirectPlayReason reason);
DirectPlayReason parseDirectPlayReason(std::string_view reason);
int directPlayReasonStatus(DirectPlayReason reason);
// Frozen retryability: only temporary operational failures are retryable;
// identity, authorization and contract failures are terminal.
bool directPlayReasonIsRetryable(DirectPlayReason reason);
bool isTransientDirectPlayReason(DirectPlayReason reason);

struct DirectPlayProblem {
    std::string type;
    std::string title;
    int status = 0;
    std::string reason; // stable wire string
    DirectPlayReason reasonCode = DirectPlayReason::Unknown;
    bool retryable = false;
    std::string detail;
    std::string instance;
};

// Strict application/problem+json parser for the direct-play failure contract.
DirectPlayParsed<DirectPlayProblem> parseDirectPlayProblem(const std::string& body);

// --- Timestamps, deadline and redaction -------------------------------------

// Strict RFC 3339 UTC timestamp to Unix seconds. Accepts `Z`/`z` or a zero
// UTC offset `+00:00`/`-00:00`; fractional seconds are accepted and truncated
// for this seconds view (the deadline helper keeps nanosecond precision).
bool parseRfc3339Utc(std::string_view text, int64_t& unixSeconds);

bool isStrongEtag(std::string_view etag);
bool looksLikeHighEntropyOpaqueHandle(std::string_view handle);

struct DirectPlayDeadline {
    bool valid = false;
    std::chrono::steady_clock::time_point at{};
    std::chrono::nanoseconds remaining{0};
};

// Conservative monotonic expiry deadline derived from expires_at - server_time
// minus the measured request latency (monotonic duration, never the TV wall
// clock). Returns valid=false when the conservative lifetime is non-positive.
DirectPlayDeadline directPlayExpiryDeadline(
    const DirectPlayGrant& grant,
    std::chrono::steady_clock::duration measuredRequestLatency,
    std::chrono::steady_clock::time_point responseReceived);

// Redaction helpers for diagnostics: never expose signed provider URLs, raw
// validators, renewal handles or bearer credentials.
std::string redactDirectPlayMediaUrl(std::string_view url);
std::string redactDirectPlayText(std::string_view text, const EtherSession& session,
                                 const DirectPlayGrant* grant = nullptr);
std::string directPlayGrantSummary(const DirectPlayGrant& grant);

// --- Client -----------------------------------------------------------------

// Converts a validated grant response into the in-memory playback binding.
// The binding carries private transport capabilities that must never be
// logged/serialized; `scopeKey` is the stable {server,account,profile} scope.
// Fails when the grant is not a complete revision-1 pinned binding.
bool directPlayBindingFromGrant(const DirectPlayGrant& grant, const std::string& scopeKey,
                                const std::string& fileId, uint64_t grantGeneration,
                                media::DirectPlayBinding& out);
std::string directPlayEtagFingerprint(std::string_view strongEtag);

enum class DirectPlayErrorKind {
    None,
    CapabilitiesUnsupported, // legacy/missing/unknown capability: catalogue only
    InvalidRequest,          // local request refused before any HTTP call
    CredentialExpired,       // HTTP/session 401 without a frozen problem body
    Forbidden,               // HTTP 403 without a frozen problem body
    Problem,                 // parsed frozen application/problem+json
    HttpFailure,             // non-2xx without a usable frozen problem body
    ContractInvalid,         // success answer malformed or wrong status
    IdentityMismatch,        // answer does not preserve the requested binding
    TransportFailure,        // no HTTP answer (timeout/transport/cancel)
};

const char* directPlayErrorKindName(DirectPlayErrorKind kind);

struct DirectPlayResult {
    bool ok = false;
    DirectPlayErrorKind error = DirectPlayErrorKind::None;
    DirectPlayParseError parseError = DirectPlayParseError::Ok;
    DirectPlayGrant grant;
    DirectPlayProblem problem;
    DirectPlayReason reason = DirectPlayReason::Unknown;
    long httpStatus = 0;
    bool retryable = false;
    std::string detail; // redacted; never contains a URL secret, token or handle
    DirectPlayDeadline deadline;

    bool succeeded() const { return ok; }
};

// Uses the same injectable Transport as EtherSession (no sockets opened here)
// and maps credentials/installation_id from the session's capabilities. A
// credential-level HTTP 401 expires that session. The owning thread must keep
// the session alive for the lifetime of the client.
class DirectPlayClient {
public:
    DirectPlayClient(Transport transport, EtherSession& session);

    DirectPlayResult issueAuto(const std::string& itemId,
                               std::stop_token cancel = {}) const;
    DirectPlayResult issueExplicit(const std::string& itemId, const std::string& fileId,
                                   std::stop_token cancel = {}) const;
    DirectPlayResult issueExactPinned(const std::string& itemId,
                                      const std::string& editionId,
                                      const std::string& representationId,
                                      int64_t byteLength,
                                      const std::string& strongEtag,
                                      std::stop_token cancel = {}) const;
    DirectPlayResult renew(const DirectPlayGrant& grant,
                           std::stop_token cancel = {}) const;

private:
    Transport transport_;
    EtherSession& session_;
};

} // namespace ether
