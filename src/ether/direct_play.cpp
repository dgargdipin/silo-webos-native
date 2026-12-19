#include "ether/direct_play.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "player/artifact_hash.hpp"

namespace ether {
namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

std::string quoted(const char* name) { return std::string("\"") + name + "\""; }

std::string replaceAll(std::string text, std::string_view needle, std::string_view replacement) {
    if (needle.empty()) return text;
    std::size_t at = 0;
    while ((at = text.find(needle, at)) != std::string::npos) {
        text.replace(at, needle.size(), replacement);
        at += replacement.size();
    }
    return text;
}

bool isSchemeChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.';
}

bool isUriDelimiter(char c) {
    switch (c) {
        case ' ': case '\t': case '\n': case '\r': case '\v': case '\f':
        case '"': case '\'': case '<': case '>': case '{': case '}': case '`':
            return true;
        default:
            return false;
    }
}

// Provider URLs are never safe in diagnostics, even with query values masked:
// replace whole URI-shaped tokens with "***" before any other redaction.
std::string maskUriTokens(std::string text) {
    std::size_t at = 0;
    while ((at = text.find("://", at)) != std::string::npos) {
        std::size_t begin = at;
        while (begin > 0 && isSchemeChar(text[begin - 1])) --begin;
        std::size_t end = at + 3;
        while (end < text.size() && !isUriDelimiter(text[end])) ++end;
        text.replace(begin, end - begin, "***");
        at = begin + 3;
    }
    return text;
}

std::string lowerAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// --- Request validation helpers --------------------------------------------

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isLeapYear(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

int daysInMonth(int year, int month) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    if (month == 2 && isLeapYear(year)) return 29;
    return kDays[month - 1];
}

// Howard Hinnant's civil-date conversion: days since 1970-01-01.
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

struct TimestampParts {
    bool ok = false;
    int64_t seconds = 0;
    int32_t nanos = 0;
};

TimestampParts parseTimestampParts(std::string_view text) {
    TimestampParts out;
    if (text.size() < 20) return out;
    auto digits = [&](std::size_t at, std::size_t count, int& value) {
        int v = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const char c = text[at + i];
            if (!isDigit(c)) return false;
            v = v * 10 + (c - '0');
        }
        value = v;
        return true;
    };
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!digits(0, 4, year) || text[4] != '-' || !digits(5, 2, month) || text[7] != '-' ||
        !digits(8, 2, day)) {
        return out;
    }
    if (text[10] != 'T' && text[10] != 't') return out;
    if (!digits(11, 2, hour) || text[13] != ':' || !digits(14, 2, minute) || text[16] != ':' ||
        !digits(17, 2, second)) {
        return out;
    }
    if (year < 0 || month < 1 || month > 12 || day < 1 || day > daysInMonth(year, month) ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return out;
    }
    std::size_t at = 19;
    int32_t nanos = 0;
    if (at < text.size() && text[at] == '.') {
        ++at;
        std::size_t count = 0;
        while (at < text.size() && isDigit(text[at])) {
            if (count < 9) {
                nanos = nanos * 10 + (text[at] - '0');
            }
            ++count;
            ++at;
        }
        if (count == 0) return out;
        for (std::size_t i = count < 9 ? count : 9; i < 9; ++i) {
            nanos *= 10;
        }
    }
    if (at >= text.size()) return out;
    const char zone = text[at];
    if (zone == 'Z' || zone == 'z') {
        if (at + 1 != text.size()) return out;
    } else if (zone == '+' || zone == '-') {
        // UTC only: a zero offset is UTC, any other offset is not.
        if (text.size() != at + 6 || text[at + 1] != '0' || text[at + 2] != '0' ||
            text[at + 3] != ':' || text[at + 4] != '0' || text[at + 5] != '0') {
            return out;
        }
    } else {
        return out;
    }
    const int64_t days = daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    out.seconds = days * 86400 + hour * 3600 + minute * 60 + second;
    out.nanos = nanos;
    out.ok = true;
    return out;
}

bool hasControlOrSpace(std::string_view text) {
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c == 0x7F) return true;
    }
    return false;
}

bool isHttpsMediaUrl(std::string_view url) {
    if (url.empty() || hasControlOrSpace(url)) return false;
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string_view::npos) return false;
    if (lowerAscii(url.substr(0, schemeEnd)) != "https") return false;
    const std::string_view rest = url.substr(schemeEnd + 3);
    if (rest.empty()) return false;
    const auto authorityEnd = rest.find_first_of("/?#");
    const std::string_view authority = rest.substr(0, authorityEnd);
    if (authority.empty()) return false;
    if (authority.find('@') != std::string_view::npos) return false; // no URL credentials
    std::string_view host = authority;
    if (!host.empty() && host.front() == '[') {
        const auto close = host.find(']');
        if (close == std::string_view::npos || close <= 1) return false;
        if (close + 1 < host.size()) {
            if (host[close + 1] != ':') return false;
            const std::string_view port = host.substr(close + 2);
            if (port.empty() || port.size() > 5) return false;
            for (const char c : port) {
                if (!isDigit(c)) return false;
            }
        }
        return true;
    }
    const auto colon = host.find(':');
    if (colon != std::string_view::npos) {
        const std::string_view port = host.substr(colon + 1);
        host = host.substr(0, colon);
        if (port.empty() || port.size() > 5) return false;
        for (const char c : port) {
            if (!isDigit(c)) return false;
        }
    }
    if (host.empty()) return false;
    for (const char c : host) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '.' || c == '_' || c == '%') continue;
        return false;
    }
    return true;
}

// --- JSON readers for direct-play responses ---------------------------------

struct Reader {
    DirectPlayParseError error = DirectPlayParseError::Ok;
    std::string detail;

    bool failed() const { return error != DirectPlayParseError::Ok; }
    void fail(DirectPlayParseError kind, std::string why) {
        if (!failed()) {
            error = kind;
            detail = std::move(why);
        }
    }
};

const json* member(Reader& r, const json& obj, const char* name) {
    if (!obj.is_object()) {
        r.fail(DirectPlayParseError::WrongType,
               std::string("expected an object holding ") + quoted(name));
        return nullptr;
    }
    const auto it = obj.find(name);
    if (it == obj.end()) {
        r.fail(DirectPlayParseError::MissingField, "missing " + quoted(name));
        return nullptr;
    }
    return &*it;
}

std::string needString(Reader& r, const json& obj, const char* name, bool nonEmpty = true) {
    const json* v = member(r, obj, name);
    if (v == nullptr) return {};
    if (!v->is_string()) {
        r.fail(DirectPlayParseError::WrongType, quoted(name) + " is not a string");
        return {};
    }
    std::string out = v->get<std::string>();
    if (nonEmpty && out.empty()) {
        r.fail(DirectPlayParseError::MissingField, quoted(name) + " is empty");
        return {};
    }
    return out;
}

bool needInteger(Reader& r, const json& obj, const char* name, int64_t& out) {
    const json* v = member(r, obj, name);
    if (v == nullptr) return false;
    if (!v->is_number_integer() || v->is_number_float()) {
        r.fail(DirectPlayParseError::WrongType, quoted(name) + " is not an integer");
        return false;
    }
    if (v->is_number_unsigned()) {
        const uint64_t value = v->get<uint64_t>();
        if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            r.fail(DirectPlayParseError::InvalidByteLength,
                   quoted(name) + " is outside signed 64-bit range");
            return false;
        }
        out = static_cast<int64_t>(value);
    } else {
        out = v->get<int64_t>();
    }
    return true;
}

bool needBool(Reader& r, const json& obj, const char* name, bool& out) {
    const json* v = member(r, obj, name);
    if (v == nullptr) return false;
    if (!v->is_boolean()) {
        r.fail(DirectPlayParseError::WrongType, quoted(name) + " is not a boolean");
        return false;
    }
    out = v->get<bool>();
    return true;
}

const json* optionalMember(const json& obj, const char* name) {
    if (!obj.is_object()) return nullptr;
    const auto it = obj.find(name);
    return it == obj.end() ? nullptr : &*it;
}

bool decode(Reader& r, const std::string& body, json& out) {
    out = json::parse(body, nullptr, false);
    if (out.is_discarded()) {
        r.fail(DirectPlayParseError::Malformed, "body is not JSON");
        return false;
    }
    if (!out.is_object()) {
        r.fail(DirectPlayParseError::Malformed, "body is not a JSON object");
        return false;
    }
    return true;
}

template <typename T>
DirectPlayParsed<T> finish(const Reader& r, T value) {
    DirectPlayParsed<T> out;
    out.error = r.error;
    out.detail = r.detail;
    out.value = std::move(value);
    return out;
}

// --- Shared request field validation ----------------------------------------

DirectPlayRequestBody refuseRequest(DirectPlayRequestError error, std::string detail) {
    DirectPlayRequestBody out;
    out.error = error;
    out.detail = std::move(detail);
    return out;
}

DirectPlayRequestError validateStrongEtagField(const std::string& etag) {
    if (etag.empty()) return DirectPlayRequestError::MissingField;
    if (!isStrongEtag(etag)) return DirectPlayRequestError::InvalidStrongEtag;
    return DirectPlayRequestError::Ok;
}

// --- Problem table ----------------------------------------------------------

struct ReasonRow {
    DirectPlayReason code;
    const char* name;
    int status;
    bool retryable;
};

constexpr ReasonRow kReasonRows[] = {
    {DirectPlayReason::InvalidRequest, "INVALID_REQUEST", 400, false},
    {DirectPlayReason::UnsupportedRevision, "UNSUPPORTED_REVISION", 400, false},
    {DirectPlayReason::InvalidSelection, "INVALID_SELECTION", 400, false},
    {DirectPlayReason::AuthRequired, "AUTH_REQUIRED", 401, false},
    {DirectPlayReason::AuthRevoked, "AUTH_REVOKED", 401, false},
    {DirectPlayReason::DirectPlayForbidden, "DIRECT_PLAY_FORBIDDEN", 403, false},
    {DirectPlayReason::ScopeMismatch, "SCOPE_MISMATCH", 403, false},
    {DirectPlayReason::ItemNotFound, "ITEM_NOT_FOUND", 404, false},
    {DirectPlayReason::OfferNotFound, "OFFER_NOT_FOUND", 404, false},
    {DirectPlayReason::GrantNotFound, "GRANT_NOT_FOUND", 404, false},
    {DirectPlayReason::InstallationChanged, "INSTALLATION_CHANGED", 409, false},
    {DirectPlayReason::EditionUnavailable, "EDITION_UNAVAILABLE", 409, false},
    {DirectPlayReason::EditionChanged, "EDITION_CHANGED", 409, false},
    {DirectPlayReason::RepresentationChanged, "REPRESENTATION_CHANGED", 409, false},
    {DirectPlayReason::GrantSuperseded, "GRANT_SUPERSEDED", 409, false},
    {DirectPlayReason::OfferExpired, "OFFER_EXPIRED", 410, false},
    {DirectPlayReason::RenewalExpired, "RENEWAL_EXPIRED", 410, false},
    {DirectPlayReason::GrantRevoked, "GRANT_REVOKED", 410, false},
    {DirectPlayReason::ValidatorChanged, "VALIDATOR_CHANGED", 412, false},
    {DirectPlayReason::LengthChanged, "LENGTH_CHANGED", 412, false},
    {DirectPlayReason::DirectOriginalUnavailable, "DIRECT_ORIGINAL_UNAVAILABLE", 422, false},
    {DirectPlayReason::ImmutableBindingUnavailable, "IMMUTABLE_BINDING_UNAVAILABLE", 422, false},
    {DirectPlayReason::StrongEtagRequired, "STRONG_ETAG_REQUIRED", 422, false},
    {DirectPlayReason::LengthRequired, "LENGTH_REQUIRED", 422, false},
    {DirectPlayReason::IdentityEncodingRequired, "IDENTITY_ENCODING_REQUIRED", 422, false},
    {DirectPlayReason::RangeUnsupported, "RANGE_UNSUPPORTED", 422, false},
    {DirectPlayReason::UntrustedOrigin, "UNTRUSTED_ORIGIN", 422, false},
    {DirectPlayReason::RateLimited, "RATE_LIMITED", 429, true},
    {DirectPlayReason::OriginInvalidResponse, "ORIGIN_INVALID_RESPONSE", 502, true},
    {DirectPlayReason::ProviderUnavailable, "PROVIDER_UNAVAILABLE", 503, true},
    {DirectPlayReason::DirectPlayUnavailable, "DIRECT_PLAY_UNAVAILABLE", 503, true},
    {DirectPlayReason::ResolutionTimeout, "RESOLUTION_TIMEOUT", 504, true},
};

const ReasonRow* rowFor(DirectPlayReason reason) {
    for (const ReasonRow& row : kReasonRows) {
        if (row.code == reason) return &row;
    }
    return nullptr;
}

bool statusRetryable(long status) {
    return status == 429 || status >= 500;
}

ClientIdentity identityFrom(const EtherSettings& settings) {
    ClientIdentity identity;
    identity.bearerToken = settings.token;
    identity.client = settings.clientName;
    identity.deviceId = settings.deviceId;
    identity.clientVersion = settings.clientVersion;
    identity.devicePlatform = settings.devicePlatform;
    identity.profileId = settings.profileId;
    identity.acceptLanguage = settings.language;
    identity.deviceName = settings.deviceName;
    return identity;
}

DirectPlayResult refuse(DirectPlayErrorKind error, std::string detail, DirectPlayReason reason,
                        long httpStatus = 0, bool retryable = false) {
    DirectPlayResult out;
    out.ok = false;
    out.error = error;
    out.reason = reason;
    out.httpStatus = httpStatus;
    out.retryable = retryable;
    out.detail = std::move(detail);
    return out;
}

DirectPlayResult redactResult(DirectPlayResult result, const EtherSession& session) {
    result.detail = session.redacted(media::redactText(result.detail));
    return result;
}

bool checkCapabilities(const EtherSession& session, DirectPlayResult& refusal) {
    const EtherSettings& settings = session.settings();
    const SettingsCheck checked = checkSettings(settings);
    if (!checked.ok) {
        refusal = redactResult(
            refuse(DirectPlayErrorKind::InvalidRequest,
                   "Ether settings are refused: " + checked.reason, DirectPlayReason::Unknown),
            session);
        return false;
    }
    if (session.status().state == SessionState::Expired) {
        refusal = redactResult(
            refuse(DirectPlayErrorKind::CredentialExpired,
                   "the Ether credential is expired" +
                       (session.status().reason.empty() ? std::string()
                                                        : ": " + session.status().reason) +
                       "; sign in again before issuing a direct-play grant",
                   DirectPlayReason::AuthRequired, 401, false),
            session);
        return false;
    }
    if (settings.token.empty() || settings.deviceId.empty()) {
        refusal = redactResult(
            refuse(DirectPlayErrorKind::InvalidRequest,
                   "direct-play grants are device-authenticated: a bearer token and "
                   "X-Silo-Device-Id are required",
                   DirectPlayReason::Unknown),
            session);
        return false;
    }
    const PlaybackCapabilities& caps = session.capabilities();
    if (session.status().state != SessionState::Authenticated || !caps.supportsDirectPlayGrants()) {
        std::string why;
        if (session.status().state != SessionState::Authenticated) {
            why = "capabilities are not established" +
                  (session.status().reason.empty() ? std::string()
                                                   : ": " + session.status().reason);
        } else if (!caps.allowed) {
            why = "capabilities report allowed=false";
        } else if (caps.installationId.empty()) {
            why = "capabilities carry no installation_id";
        } else if (caps.revision != "ether-playback-v3") {
            why = "capabilities revision is not ether-playback-v3";
        } else if (std::find(caps.protocolVersions.begin(), caps.protocolVersions.end(), 3) ==
                   caps.protocolVersions.end()) {
            why = "capabilities do not offer playback protocol 3";
        } else if (std::find(caps.features.begin(), caps.features.end(),
                             kDirectPlayGrantsFeature) == caps.features.end()) {
            why = std::string("capabilities do not advertise ") + kDirectPlayGrantsFeature;
        } else if (!caps.directPlayGrantsRevision.has_value()) {
            why = "capabilities are missing direct_play_grants";
        } else {
            why = "capabilities advertise unknown direct_play_grants revision " +
                  std::to_string(*caps.directPlayGrantsRevision);
        }
        refusal = redactResult(
            refuse(DirectPlayErrorKind::CapabilitiesUnsupported,
                   "direct-play grant v1 is unsupported (" + why +
                       "): catalogue only; never falling back to playback/start",
                   DirectPlayReason::UnsupportedRevision, 0, false),
            session);
        return false;
    }
    return true;
}

bool verifyIssueGrant(const DirectPlayGrant& grant, const DirectPlayGrantRequest& request,
                      std::string& why) {
    if (grant.itemId != request.itemId) {
        why = "grant item_id does not match the requested item";
        return false;
    }
    if (request.selection == "auto") {
        if (grant.selection != "auto") {
            why = "grant selection is not \"auto\" as requested";
            return false;
        }
        return true;
    }
    if (grant.selection != "explicit") {
        why = "grant selection is not \"explicit\" as requested";
        return false;
    }
    if (!request.fileId.empty()) {
        // The scoped offer is a selector; the server resolves it to an explicit
        // edition/representation. Nothing further can be compared client-side.
        return true;
    }
    if (grant.editionId != request.editionId) {
        why = "grant edition_id does not preserve the pinned edition";
        return false;
    }
    if (grant.representationId != request.representationId) {
        why = "grant representation_id does not preserve the pinned representation";
        return false;
    }
    if (grant.byteLength != request.byteLength) {
        why = "grant byte_length does not preserve the pinned length";
        return false;
    }
    if (grant.strongEtag != request.strongEtag) {
        why = "grant strong_etag does not preserve the pinned validator";
        return false;
    }
    return true;
}

bool verifyRenewalGrant(const DirectPlayGrant& grant, const DirectPlayGrant& previous,
                        std::string& why) {
    if (grant.selection != previous.selection) {
        why = "renewal did not preserve the original selection";
        return false;
    }
    if (grant.itemId != previous.itemId) {
        why = "renewal did not preserve item_id";
        return false;
    }
    if (grant.editionId != previous.editionId) {
        why = "renewal did not preserve edition_id";
        return false;
    }
    if (grant.representationId != previous.representationId) {
        why = "renewal did not preserve representation_id";
        return false;
    }
    if (grant.byteLength != previous.byteLength) {
        why = "renewal did not preserve byte_length";
        return false;
    }
    if (grant.strongEtag != previous.strongEtag) {
        why = "renewal did not preserve strong_etag";
        return false;
    }
    if (grant.contentEncoding != previous.contentEncoding) {
        why = "renewal did not preserve content_encoding";
        return false;
    }
    if (grant.grantId == previous.grantId) {
        why = "renewal did not rotate grant_id";
        return false;
    }
    if (grant.renewalHandle == previous.renewalHandle) {
        why = "renewal did not rotate renewal_handle";
        return false;
    }
    if (grant.mediaUrl == previous.mediaUrl) {
        why = "renewal did not rotate media_url";
        return false;
    }
    return true;
}

DirectPlayResult performPost(const Transport& transport, EtherSession& session,
                             const std::string& path, long expectedStatus,
                             const DirectPlayRequestBody& built,
                             const std::function<bool(const DirectPlayGrant&, std::string&)>& verify,
                             std::stop_token cancel = {}) {
    if (cancel.stop_requested()) {
        return redactResult(
            refuse(DirectPlayErrorKind::TransportFailure, "direct-play request cancelled",
                   DirectPlayReason::Unknown, 0, false),
            session);
    }
    if (!built.ok()) {
        return redactResult(
            refuse(DirectPlayErrorKind::InvalidRequest,
                   std::string("direct-play request refused: ") +
                       directPlayRequestErrorName(built.error) + ": " + built.detail,
                   DirectPlayReason::InvalidRequest),
            session);
    }
    if (!transport) {
        return redactResult(
            refuse(DirectPlayErrorKind::InvalidRequest, "no transport injected",
                   DirectPlayReason::Unknown),
            session);
    }

    const SettingsCheck checked = checkSettings(session.settings());
    if (!checked.ok) {
        return redactResult(
            refuse(DirectPlayErrorKind::InvalidRequest,
                   "Ether settings are refused: " + checked.reason, DirectPlayReason::Unknown),
            session);
    }

    HttpRequest request;
    request.method = "POST";
    request.url = checked.normalizedBaseUrl + path;
    request.body = built.body;
    request.identity = identityFrom(session.settings());
    request.cancel = cancel;
    // perform() also adds Content-Type for a non-empty body; carrying it here
    // makes the documented header explicit for injected transports too.
    request.extraHeaders["Content-Type"] = "application/json";

    const auto requestStarted = std::chrono::steady_clock::now();
    const HttpResponse response = transport(request);
    const auto responseReceived = std::chrono::steady_clock::now();
    const bool gotHttpResponse =
        response.error == HttpError::Ok || response.error == HttpError::Status;
    const long status = response.status;
    const auto parsedProblem = gotHttpResponse && (status < 200 || status >= 300)
                                   ? parseDirectPlayProblem(response.body)
                                   : DirectPlayParsed<DirectPlayProblem>{};
    // A completed credential refusal still matters if Back cancels playback
    // after the answer arrived. A different session generation is fenced by
    // the owning worker. An edition/grant refusal (403/410) is not a sign-out.
    const bool credentialRefused =
        gotHttpResponse && status == 401 &&
        (!parsedProblem.ok() ||
         (parsedProblem.value.status == status &&
          (parsedProblem.value.reasonCode == DirectPlayReason::AuthRequired ||
           parsedProblem.value.reasonCode == DirectPlayReason::AuthRevoked)));
    if (credentialRefused) session.expire();
    if (cancel.stop_requested() && !credentialRefused) {
        return redactResult(
            refuse(DirectPlayErrorKind::TransportFailure, "direct-play request cancelled",
                   DirectPlayReason::Unknown, 0, false),
            session);
    }

    if (!gotHttpResponse) {
        const bool retryable =
            response.error == HttpError::Timeout || response.error == HttpError::Transport;
        const std::string why =
            std::string("direct-play request got no answer: ") + httpErrorName(response.error) +
            (response.detail.empty() ? std::string() : ": " + response.detail);
        return redactResult(
            refuse(DirectPlayErrorKind::TransportFailure, why, DirectPlayReason::Unknown, 0,
                   retryable),
            session);
    }

    if (status >= 200 && status < 300 && status != expectedStatus) {
        return redactResult(
            refuse(DirectPlayErrorKind::ContractInvalid,
                   "direct-play answered HTTP " + std::to_string(status) + "; expected " +
                       std::to_string(expectedStatus),
                   DirectPlayReason::InvalidRequest, status, false),
            session);
    }

    if (status < 200 || status >= 300) {
        if (parsedProblem.ok()) {
            if (parsedProblem.value.status == status) {
                DirectPlayResult out = refuse(
                    DirectPlayErrorKind::Problem,
                    "direct-play problem " + parsedProblem.value.reason + " (HTTP " +
                        std::to_string(status) + ")",
                    parsedProblem.value.reasonCode, status, parsedProblem.value.retryable);
                // A malicious server can put URLs or credentials in any prose
                // field; sanitize the typed problem before exposing it.
                DirectPlayProblem problem = parsedProblem.value;
                problem.type = redactDirectPlayText(problem.type, session);
                problem.title = redactDirectPlayText(problem.title, session);
                problem.detail = redactDirectPlayText(problem.detail, session);
                problem.instance = redactDirectPlayText(problem.instance, session);
                out.problem = std::move(problem);
                return redactResult(std::move(out), session);
            }
            return redactResult(
                refuse(DirectPlayErrorKind::HttpFailure,
                       "direct-play answered HTTP " + std::to_string(status) +
                           " with a mismatched problem status",
                       DirectPlayReason::Unknown, status, statusRetryable(status)),
                session);
        }
        if (status == 401) {
            return redactResult(
                refuse(DirectPlayErrorKind::CredentialExpired,
                       "direct-play answered HTTP 401: credential or device grant refused",
                       DirectPlayReason::AuthRequired, status, false),
                session);
        }
        if (status == 403) {
            return redactResult(
                refuse(DirectPlayErrorKind::Forbidden,
                       "direct-play answered HTTP 403: forbidden for this scope",
                       DirectPlayReason::DirectPlayForbidden, status, false),
                session);
        }
        return redactResult(
            refuse(DirectPlayErrorKind::HttpFailure,
                   "direct-play answered HTTP " + std::to_string(status),
                   DirectPlayReason::Unknown, status, statusRetryable(status)),
            session);
    }

    const DirectPlayParsed<DirectPlayGrant> parsed = parseDirectPlayGrant(response.body);
    if (!parsed.ok()) {
        DirectPlayResult out = refuse(
            DirectPlayErrorKind::ContractInvalid,
            std::string("direct-play grant refused: ") + directPlayParseErrorName(parsed.error) +
                ": " + parsed.detail,
            DirectPlayReason::InvalidRequest, status, false);
        out.parseError = parsed.error;
        return redactResult(std::move(out), session);
    }

    std::string mismatch;
    if (!verify(parsed.value, mismatch)) {
        return redactResult(
            refuse(DirectPlayErrorKind::IdentityMismatch, mismatch,
                   DirectPlayReason::InvalidRequest, status, false),
            session);
    }

    DirectPlayResult out;
    out.ok = true;
    out.error = DirectPlayErrorKind::None;
    out.grant = parsed.value;
    out.httpStatus = status;
    out.retryable = false;
    out.deadline = directPlayExpiryDeadline(parsed.value, responseReceived - requestStarted,
                                            responseReceived);
    out.detail = redactDirectPlayText(directPlayGrantSummary(parsed.value), session, &parsed.value);
    return out;
}

} // namespace

// --- Public helpers ---------------------------------------------------------

const char* directPlayRequestErrorName(DirectPlayRequestError error) {
    switch (error) {
        case DirectPlayRequestError::Ok: return "ok";
        case DirectPlayRequestError::MissingField: return "missing_field";
        case DirectPlayRequestError::InvalidSelection: return "invalid_selection";
        case DirectPlayRequestError::AmbiguousSelection: return "ambiguous_selection";
        case DirectPlayRequestError::InvalidByteLength: return "invalid_byte_length";
        case DirectPlayRequestError::InvalidStrongEtag: return "invalid_strong_etag";
        case DirectPlayRequestError::InvalidContentEncoding: return "invalid_content_encoding";
        case DirectPlayRequestError::UnsupportedRevision: return "unsupported_revision";
    }
    return "unknown";
}

const char* directPlayParseErrorName(DirectPlayParseError error) {
    switch (error) {
        case DirectPlayParseError::Ok: return "ok";
        case DirectPlayParseError::Malformed: return "malformed";
        case DirectPlayParseError::MissingField: return "missing_field";
        case DirectPlayParseError::WrongType: return "wrong_type";
        case DirectPlayParseError::UnsupportedVersion: return "unsupported_version";
        case DirectPlayParseError::InvalidGrantKind: return "invalid_grant_kind";
        case DirectPlayParseError::InvalidSelection: return "invalid_selection";
        case DirectPlayParseError::InvalidByteLength: return "invalid_byte_length";
        case DirectPlayParseError::InvalidStrongEtag: return "invalid_strong_etag";
        case DirectPlayParseError::InvalidContentEncoding: return "invalid_content_encoding";
        case DirectPlayParseError::InvalidMediaUrl: return "invalid_media_url";
        case DirectPlayParseError::InvalidTimestamp: return "invalid_timestamp";
        case DirectPlayParseError::InvalidRenewalHandle: return "invalid_renewal_handle";
        case DirectPlayParseError::InvalidReason: return "invalid_reason";
        case DirectPlayParseError::InvalidProblem: return "invalid_problem";
    }
    return "unknown";
}

const char* directPlayErrorKindName(DirectPlayErrorKind kind) {
    switch (kind) {
        case DirectPlayErrorKind::None: return "none";
        case DirectPlayErrorKind::CapabilitiesUnsupported: return "capabilities_unsupported";
        case DirectPlayErrorKind::InvalidRequest: return "invalid_request";
        case DirectPlayErrorKind::CredentialExpired: return "credential_expired";
        case DirectPlayErrorKind::Forbidden: return "forbidden";
        case DirectPlayErrorKind::Problem: return "problem";
        case DirectPlayErrorKind::HttpFailure: return "http_failure";
        case DirectPlayErrorKind::ContractInvalid: return "contract_invalid";
        case DirectPlayErrorKind::IdentityMismatch: return "identity_mismatch";
        case DirectPlayErrorKind::TransportFailure: return "transport_failure";
    }
    return "unknown";
}

bool isStrongEtag(std::string_view etag) {
    if (etag.size() < 3 || etag.front() != '"' || etag.back() != '"') return false;
    for (std::size_t i = 1; i + 1 < etag.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(etag[i]);
        if (c == '"') return false;
        if (c == 0x21 || (c >= 0x23 && c <= 0x7E) || c >= 0x80) continue;
        return false;
    }
    return true;
}

bool looksLikeHighEntropyOpaqueHandle(std::string_view handle) {
    if (handle.size() < 8 || handle.size() > 4096) return false;
    std::set<unsigned char> distinct;
    bool hasLetter = false;
    bool hasDigit = false;
    std::size_t maxRun = 0;
    std::size_t run = 0;
    char previous = '\0';
    for (const char ch : handle) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x21 || c > 0x7E) return false; // printable opaque token only
        if (std::isalpha(c)) hasLetter = true;
        if (std::isdigit(c)) hasDigit = true;
        distinct.insert(c);
        if (ch == previous) {
            ++run;
        } else {
            run = 1;
            previous = ch;
        }
        maxRun = std::max(maxRun, run);
    }
    if (distinct.size() < 4) return false;
    if (!hasLetter && !hasDigit) return false;
    if (maxRun >= 3 && maxRun * 2 > handle.size()) return false;
    return true;
}

bool parseRfc3339Utc(std::string_view text, int64_t& unixSeconds) {
    const TimestampParts parts = parseTimestampParts(text);
    if (!parts.ok) return false;
    unixSeconds = parts.seconds;
    return true;
}

// $TERM
bool isAutoPlaceholderFileId(std::string_view fileId) {
    std::string value;
    for (const char ch : fileId) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        value.push_back(static_cast<char>(std::tolower(c)));
    }
    if (value.empty()) return true;
    if (value == "auto" || value == "automatic" || value == "placeholder" ||
        value == "auto_placeholder" || value == "auto-placeholder") {
        return true;
    }
    return value.rfind("auto:", 0) == 0 || value.rfind("auto-", 0) == 0 ||
           value.rfind("auto/", 0) == 0 || value.rfind("placeholder:", 0) == 0 ||
           value.rfind("placeholder-", 0) == 0;
}

DirectPlayRequestBody buildGrantRequest(const std::string& installationId,
                                        const DirectPlayGrantRequest& request) {
    if (installationId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "installation_id is required");
    }
    if (request.itemId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "item_id is required");
    }
    const bool hasFile = !request.fileId.empty();
    const bool hasPinnedAny = !request.editionId.empty() || !request.representationId.empty() ||
                              request.byteLength != 0 || !request.strongEtag.empty();

    json body{{"revision", kDirectPlayGrantRevision},
              {"installation_id", installationId},
              {"item_id", request.itemId}};

    if (request.selection == "auto") {
        if (hasFile || hasPinnedAny) {
            return refuseRequest(DirectPlayRequestError::AmbiguousSelection,
                                 "selection \"auto\" cannot carry file_id or pinned selector fields");
        }
        body["selection"] = "auto";
    } else if (request.selection == "explicit") {
        if (hasFile && hasPinnedAny) {
            return refuseRequest(DirectPlayRequestError::AmbiguousSelection,
                                 "explicit selection mixes file_id with pinned retry/resume fields");
        }
        if (hasFile) {
            if (isAutoPlaceholderFileId(request.fileId)) {
                return refuseRequest(DirectPlayRequestError::InvalidSelection,
                                     "explicit selection cannot use an Auto/placeholder file_id");
            }
            body["selection"] = "explicit";
            body["file_id"] = request.fileId;
        } else if (hasPinnedAny) {
            if (request.editionId.empty() || request.representationId.empty() ||
                request.strongEtag.empty()) {
                return refuseRequest(DirectPlayRequestError::MissingField,
                                     "exact pinned selection requires edition_id, representation_id, "
                                     "byte_length and strong_etag together");
            }
            if (request.byteLength <= 0) {
                return refuseRequest(DirectPlayRequestError::InvalidByteLength,
                                     "byte_length must be a positive signed 64-bit integer");
            }
            const DirectPlayRequestError etagError = validateStrongEtagField(request.strongEtag);
            if (etagError != DirectPlayRequestError::Ok) {
                return refuseRequest(etagError, "strong_etag must be an exact quoted strong tag");
            }
            body["selection"] = "explicit";
            body["edition_id"] = request.editionId;
            body["representation_id"] = request.representationId;
            body["byte_length"] = request.byteLength;
            body["strong_etag"] = request.strongEtag;
        } else {
            return refuseRequest(DirectPlayRequestError::MissingField,
                                 "explicit selection needs either file_id or the pinned "
                                 "edition_id/representation_id/byte_length/strong_etag fields");
        }
    } else if (request.selection.empty()) {
        return refuseRequest(DirectPlayRequestError::InvalidSelection,
                             "selection is required and must be \"auto\" or \"explicit\"");
    } else {
        return refuseRequest(DirectPlayRequestError::InvalidSelection,
                             "selection must be \"auto\" or \"explicit\"");
    }

    DirectPlayRequestBody out;
    out.body = body.dump();
    return out;
}

DirectPlayRequestBody buildAutoGrantRequest(const std::string& installationId,
                                            const std::string& itemId) {
    DirectPlayGrantRequest request;
    request.itemId = itemId;
    request.selection = "auto";
    return buildGrantRequest(installationId, request);
}

DirectPlayRequestBody buildExplicitFileGrantRequest(const std::string& installationId,
                                                    const std::string& itemId,
                                                    const std::string& fileId) {
    if (fileId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "file_id is required");
    }
    DirectPlayGrantRequest request;
    request.itemId = itemId;
    request.selection = "explicit";
    request.fileId = fileId;
    return buildGrantRequest(installationId, request);
}

DirectPlayRequestBody buildExactPinnedGrantRequest(const std::string& installationId,
                                                   const std::string& itemId,
                                                   const std::string& editionId,
                                                   const std::string& representationId,
                                                   int64_t byteLength,
                                                   const std::string& strongEtag) {
    DirectPlayGrantRequest request;
    request.itemId = itemId;
    request.selection = "explicit";
    request.editionId = editionId;
    request.representationId = representationId;
    request.byteLength = byteLength;
    request.strongEtag = strongEtag;
    return buildGrantRequest(installationId, request);
}

DirectPlayRequestBody buildRenewGrantRequest(const std::string& installationId,
                                             const DirectPlayGrant& grant) {
    if (installationId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "installation_id is required");
    }
    if (grant.revision != kDirectPlayGrantRevision) {
        return refuseRequest(DirectPlayRequestError::UnsupportedRevision,
                             "renewal requires grant revision 1");
    }
    if (grant.grantId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "grant_id is required");
    }
    if (!looksLikeHighEntropyOpaqueHandle(grant.renewalHandle)) {
        return refuseRequest(DirectPlayRequestError::MissingField,
                             "renewal_handle is missing or not an opaque high-entropy handle");
    }
    if (grant.itemId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "item_id is required");
    }
    if (grant.editionId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "edition_id is required");
    }
    if (grant.representationId.empty()) {
        return refuseRequest(DirectPlayRequestError::MissingField, "representation_id is required");
    }
    if (grant.byteLength <= 0) {
        return refuseRequest(DirectPlayRequestError::InvalidByteLength,
                             "byte_length must be a positive signed 64-bit integer");
    }
    const DirectPlayRequestError etagError = validateStrongEtagField(grant.strongEtag);
    if (etagError != DirectPlayRequestError::Ok) {
        return refuseRequest(etagError, "strong_etag must be an exact quoted strong tag");
    }
    if (grant.contentEncoding != "identity") {
        return refuseRequest(DirectPlayRequestError::InvalidContentEncoding,
                             "content_encoding must be \"identity\"");
    }
    if (grant.selection != "auto" && grant.selection != "explicit") {
        return refuseRequest(DirectPlayRequestError::InvalidSelection,
                             "selection must be \"auto\" or \"explicit\"");
    }
    json body{{"revision", kDirectPlayGrantRevision},
              {"installation_id", installationId},
              {"grant_id", grant.grantId},
              {"renewal_handle", grant.renewalHandle},
              {"item_id", grant.itemId},
              {"edition_id", grant.editionId},
              {"representation_id", grant.representationId},
              {"byte_length", grant.byteLength},
              {"strong_etag", grant.strongEtag},
              {"content_encoding", grant.contentEncoding}};
    DirectPlayRequestBody out;
    out.body = body.dump();
    return out;
}

DirectPlayParsed<DirectPlayGrant> parseDirectPlayGrant(const std::string& body) {
    Reader r;
    json doc;
    DirectPlayGrant out;
    if (decode(r, body, doc)) {
        int64_t revision = 0;
        if (needInteger(r, doc, "revision", revision)) {
            if (revision != kDirectPlayGrantRevision) {
                r.fail(DirectPlayParseError::UnsupportedVersion,
                       "\"revision\" is not 1");
            } else {
                out.revision = 1;
            }
        }
        out.grantId = needString(r, doc, "grant_id");
        out.kind = needString(r, doc, "kind");
        if (!r.failed() && out.kind != "direct_original") {
            r.fail(DirectPlayParseError::InvalidGrantKind, "\"kind\" is not \"direct_original\"");
        }
        out.selection = needString(r, doc, "selection");
        if (!r.failed() && out.selection != "auto" && out.selection != "explicit") {
            r.fail(DirectPlayParseError::InvalidSelection,
                   "\"selection\" is not \"auto\" or \"explicit\"");
        }
        out.itemId = needString(r, doc, "item_id");
        out.editionId = needString(r, doc, "edition_id");
        out.representationId = needString(r, doc, "representation_id");

        const json* length = member(r, doc, "byte_length");
        if (length != nullptr) {
            if (!length->is_number_integer() || length->is_number_float()) {
                r.fail(DirectPlayParseError::WrongType,
                       "\"byte_length\" is not an integer (no floating-point conversion)");
            } else if (length->is_number_unsigned()) {
                const uint64_t value = length->get<uint64_t>();
                if (value == 0 ||
                    value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                    r.fail(DirectPlayParseError::InvalidByteLength,
                           "\"byte_length\" is not a positive signed 64-bit integer");
                } else {
                    out.byteLength = static_cast<int64_t>(value);
                }
            } else {
                const int64_t value = length->get<int64_t>();
                if (value <= 0) {
                    r.fail(DirectPlayParseError::InvalidByteLength,
                           "\"byte_length\" is not a positive signed 64-bit integer");
                } else {
                    out.byteLength = value;
                }
            }
        }

        out.strongEtag = needString(r, doc, "strong_etag");
        if (!r.failed() && !isStrongEtag(out.strongEtag)) {
            r.fail(DirectPlayParseError::InvalidStrongEtag,
                   "\"strong_etag\" is not an exact quoted strong entity-tag");
        }
        out.contentEncoding = needString(r, doc, "content_encoding");
        if (!r.failed() && out.contentEncoding != "identity") {
            r.fail(DirectPlayParseError::InvalidContentEncoding,
                   "\"content_encoding\" is not \"identity\"");
        }
        out.mediaUrl = needString(r, doc, "media_url");
        if (!r.failed() && !isHttpsMediaUrl(out.mediaUrl)) {
            // Never quote the URL: it may be signed and provider-controlled.
            r.fail(DirectPlayParseError::InvalidMediaUrl,
                   "\"media_url\" is not an absolute HTTPS media URL");
        }
        out.expiresAt = needString(r, doc, "expires_at");
        out.serverTime = needString(r, doc, "server_time");
        if (!r.failed()) {
            const TimestampParts expires = parseTimestampParts(out.expiresAt);
            const TimestampParts server = parseTimestampParts(out.serverTime);
            if (!expires.ok || !server.ok) {
                r.fail(DirectPlayParseError::InvalidTimestamp,
                       "\"expires_at\" and \"server_time\" must be RFC 3339 UTC timestamps");
            } else if (expires.seconds < server.seconds ||
                       (expires.seconds == server.seconds && expires.nanos <= server.nanos)) {
                r.fail(DirectPlayParseError::InvalidTimestamp,
                       "\"expires_at\" must be later than \"server_time\"");
            }
        }
        out.renewalHandle = needString(r, doc, "renewal_handle");
        if (!r.failed() && !looksLikeHighEntropyOpaqueHandle(out.renewalHandle)) {
            r.fail(DirectPlayParseError::InvalidRenewalHandle,
                   "\"renewal_handle\" is not an opaque high-entropy handle");
        }
    }
    return finish(r, std::move(out));
}

DirectPlayParsed<DirectPlayGrant> parseDirectPlayGrantResponse(const std::string& body) {
    return parseDirectPlayGrant(body);
}

std::string directPlayEtagFingerprint(std::string_view strongEtag) {
    if (strongEtag.empty()) return {};
    return player::sha256Hex(strongEtag.data(), strongEtag.size()).substr(0, 16);
}

bool directPlayBindingFromGrant(const DirectPlayGrant& grant, const std::string& scopeKey,
                                const std::string& fileId, uint64_t grantGeneration,
                                media::DirectPlayBinding& out) {
    out = media::DirectPlayBinding{};
    if (grant.revision != kDirectPlayGrantRevision || scopeKey.empty() || grant.grantId.empty() ||
        grant.kind != "direct_original" || grant.byteLength <= 0 ||
        !isStrongEtag(grant.strongEtag) || grant.contentEncoding != "identity" ||
        grant.mediaUrl.empty() || grant.renewalHandle.empty()) {
        return false;
    }
    out.revision = grant.revision;
    out.scopeKey = scopeKey;
    out.itemId = grant.itemId;
    out.selection = grant.selection;
    out.fileId = fileId;
    out.editionId = grant.editionId;
    out.representationId = grant.representationId;
    out.byteLength = grant.byteLength;
    out.contentEncoding = grant.contentEncoding;
    out.etagFingerprint = directPlayEtagFingerprint(grant.strongEtag);
    out.grantId = grant.grantId;
    out.grantGeneration = grantGeneration;
    out.mediaUrl = grant.mediaUrl;
    out.strongEtag = grant.strongEtag;
    out.renewalHandle = grant.renewalHandle;
    out.expiresAt = grant.expiresAt;
    out.serverTime = grant.serverTime;
    parseRfc3339Utc(grant.expiresAt, out.expiresAtUnix);
    parseRfc3339Utc(grant.serverTime, out.serverTimeUnix);
    return out.pinned();
}

const char* directPlayReasonName(DirectPlayReason reason) {
    if (const ReasonRow* row = rowFor(reason); row != nullptr) return row->name;
    return "UNKNOWN";
}

DirectPlayReason parseDirectPlayReason(std::string_view reason) {
    for (const ReasonRow& row : kReasonRows) {
        if (reason == row.name) return row.code;
    }
    return DirectPlayReason::Unknown;
}

int directPlayReasonStatus(DirectPlayReason reason) {
    if (const ReasonRow* row = rowFor(reason); row != nullptr) return row->status;
    return 0;
}

bool directPlayReasonIsRetryable(DirectPlayReason reason) {
    if (const ReasonRow* row = rowFor(reason); row != nullptr) return row->retryable;
    return false;
}

bool isTransientDirectPlayReason(DirectPlayReason reason) {
    return directPlayReasonIsRetryable(reason);
}

DirectPlayParsed<DirectPlayProblem> parseDirectPlayProblem(const std::string& body) {
    Reader r;
    json doc;
    DirectPlayProblem out;
    if (decode(r, body, doc)) {
        out.type = needString(r, doc, "type");
        out.title = needString(r, doc, "title", false);
        int64_t status = 0;
        if (needInteger(r, doc, "status", status)) {
            if (status < 100 || status > 599) {
                r.fail(DirectPlayParseError::InvalidProblem,
                       "\"status\" is not an HTTP status code");
            } else {
                out.status = static_cast<int>(status);
            }
        }
        out.reason = needString(r, doc, "reason");
        out.reasonCode = parseDirectPlayReason(out.reason);
        if (!r.failed() && out.reasonCode == DirectPlayReason::Unknown) {
            r.fail(DirectPlayParseError::InvalidReason,
                   "\"reason\" is not a frozen direct-play v1 reason");
        }
        bool retryable = false;
        if (needBool(r, doc, "retryable", retryable)) {
            out.retryable = retryable;
        }
        if (const json* detail = optionalMember(doc, "detail"); detail != nullptr) {
            if (!detail->is_string()) {
                r.fail(DirectPlayParseError::WrongType, "\"detail\" is not a string");
            } else {
                out.detail = detail->get<std::string>();
            }
        }
        if (const json* instance = optionalMember(doc, "instance"); instance != nullptr) {
            if (!instance->is_string()) {
                r.fail(DirectPlayParseError::WrongType, "\"instance\" is not a string");
            } else {
                out.instance = instance->get<std::string>();
            }
        }
        if (!r.failed()) {
            if (out.status != directPlayReasonStatus(out.reasonCode)) {
                r.fail(DirectPlayParseError::InvalidProblem,
                       "\"status\" does not match the frozen reason status");
            } else if (out.retryable != directPlayReasonIsRetryable(out.reasonCode)) {
                r.fail(DirectPlayParseError::InvalidProblem,
                       "\"retryable\" does not match the frozen reason classification");
            }
        }
    }
    return finish(r, std::move(out));
}

DirectPlayDeadline directPlayExpiryDeadline(const DirectPlayGrant& grant,
                                            std::chrono::steady_clock::duration measuredRequestLatency,
                                            std::chrono::steady_clock::time_point responseReceived) {
    DirectPlayDeadline out;
    const TimestampParts expires = parseTimestampParts(grant.expiresAt);
    const TimestampParts server = parseTimestampParts(grant.serverTime);
    if (!expires.ok || !server.ok) return out;
    const int64_t seconds = expires.seconds - server.seconds;
    const int64_t nanos = static_cast<int64_t>(expires.nanos) - server.nanos;
    const std::chrono::nanoseconds ttl =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::seconds(seconds)) +
        std::chrono::nanoseconds(nanos);
    if (ttl <= 0ns) return out;
    if (measuredRequestLatency < std::chrono::steady_clock::duration::zero()) {
        measuredRequestLatency = std::chrono::steady_clock::duration::zero();
    }
    const auto latency = std::chrono::duration_cast<std::chrono::nanoseconds>(measuredRequestLatency);
    if (latency >= ttl) return out;
    out.remaining = ttl - latency;
    out.at = responseReceived + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                     out.remaining);
    out.valid = true;
    return out;
}

std::string redactDirectPlayMediaUrl(std::string_view url) {
    return media::redactUri(url);
}

std::string redactDirectPlayText(std::string_view text, const EtherSession& session,
                                 const DirectPlayGrant* grant) {
    std::string out(text);
    if (grant != nullptr) {
        for (const std::string* secret :
             {&grant->mediaUrl, &grant->renewalHandle, &grant->strongEtag}) {
            if (!secret->empty()) out = replaceAll(std::move(out), *secret, "***");
        }
    }
    out = maskUriTokens(std::move(out));
    out = media::redactText(out);
    return session.redacted(out);
}

std::string directPlayGrantSummary(const DirectPlayGrant& grant) {
    std::string out = "direct_play_grant kind=";
    out += grant.kind;
    out += " selection=" + grant.selection;
    out += " item=" + grant.itemId;
    out += " edition=" + grant.editionId;
    out += " representation=" + grant.representationId;
    out += " bytes=" + std::to_string(grant.byteLength);
    out += " encoding=" + grant.contentEncoding;
    out += " strong_etag=*** renewal_handle=*** media_url=***";
    return out;
}

// --- Client -----------------------------------------------------------------

DirectPlayClient::DirectPlayClient(Transport transport, EtherSession& session)
    : transport_(std::move(transport)), session_(session) {}

DirectPlayResult DirectPlayClient::issueAuto(const std::string& itemId,
                                             std::stop_token cancel) const {
    DirectPlayResult refusal;
    if (!checkCapabilities(session_, refusal)) return refusal;
    DirectPlayGrantRequest request;
    request.itemId = itemId;
    request.selection = "auto";
    DirectPlayRequestBody built =
        buildGrantRequest(session_.capabilities().installationId, request);
    return performPost(
        transport_, session_, kDirectPlayGrantsPath, 201, built,
        [&request](const DirectPlayGrant& grant, std::string& why) {
            return verifyIssueGrant(grant, request, why);
        },
        cancel);
}

DirectPlayResult DirectPlayClient::issueExplicit(const std::string& itemId,
                                                 const std::string& fileId,
                                                 std::stop_token cancel) const {
    DirectPlayResult refusal;
    if (!checkCapabilities(session_, refusal)) return refusal;
    DirectPlayGrantRequest request;
    request.itemId = itemId;
    request.selection = "explicit";
    request.fileId = fileId;
    DirectPlayRequestBody built =
        buildGrantRequest(session_.capabilities().installationId, request);
    return performPost(
        transport_, session_, kDirectPlayGrantsPath, 201, built,
        [&request](const DirectPlayGrant& grant, std::string& why) {
            return verifyIssueGrant(grant, request, why);
        },
        cancel);
}

DirectPlayResult DirectPlayClient::issueExactPinned(const std::string& itemId,
                                                    const std::string& editionId,
                                                    const std::string& representationId,
                                                    int64_t byteLength,
                                                    const std::string& strongEtag,
                                                    std::stop_token cancel) const {
    DirectPlayResult refusal;
    if (!checkCapabilities(session_, refusal)) return refusal;
    DirectPlayGrantRequest request;
    request.itemId = itemId;
    request.selection = "explicit";
    request.editionId = editionId;
    request.representationId = representationId;
    request.byteLength = byteLength;
    request.strongEtag = strongEtag;
    DirectPlayRequestBody built =
        buildGrantRequest(session_.capabilities().installationId, request);
    return performPost(
        transport_, session_, kDirectPlayGrantsPath, 201, built,
        [&request](const DirectPlayGrant& grant, std::string& why) {
            return verifyIssueGrant(grant, request, why);
        },
        cancel);
}

DirectPlayResult DirectPlayClient::renew(const DirectPlayGrant& grant,
                                         std::stop_token cancel) const {
    DirectPlayResult refusal;
    if (!checkCapabilities(session_, refusal)) return refusal;
    DirectPlayRequestBody built =
        buildRenewGrantRequest(session_.capabilities().installationId, grant);
    return performPost(
        transport_, session_, kDirectPlayRenewPath, 200, built,
        [&grant](const DirectPlayGrant& renewed, std::string& why) {
            return verifyRenewalGrant(renewed, grant, why);
        },
        cancel);
}

} // namespace ether
