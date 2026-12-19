// Frozen Ether direct-play grant v1 client contract tests
// (endtoend-rulings.md §1, §5.2). This layer never touches playback/start or
// playback/stop and never falls back to managed playback when grants are
// unsupported: missing/legacy/unknown capabilities are catalogue only.
#include <doctest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ether/direct_play.hpp"
#include "ether/session.hpp"

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

constexpr const char* kToken = "SECRET-TOKEN";
constexpr const char* kMediaSignature = "teSTsig123";

ether::HttpResponse reply(int status, std::string body) {
    ether::HttpResponse response;
    response.status = status;
    response.body = std::move(body);
    return response;
}

ether::EtherSettings goodSettings() {
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.local:8090/silo";
    settings.token = kToken;
    settings.profileId = "profile-1";
    settings.clientName = "silo-native";
    settings.clientVersion = "0.1.0";
    settings.deviceId = "living-room-tv";
    settings.deviceName = "Living Room";
    settings.devicePlatform = "webos";
    settings.language = "en-US";
    return settings;
}

json capabilitiesDoc() {
    return json{{"revision", "ether-playback-v3"},
                {"state", "available"},
                {"allowed", true},
                {"installation_id", "install-1"},
                {"protocol_versions", {3}},
                {"features", {"playback_plan_v3", "ether_direct_play_grants_v1"}},
                {"deliveries", {"original_http", "server_transcode_hls", "server_remux_hls"}},
                {"direct_play_grants", {{"revision", 1}}}};
}

std::string capabilitiesBody() { return capabilitiesDoc().dump(); }

std::string grantBody() {
    return json{{"revision", 1},
                {"grant_id", "g_synthetic_9f3c"},
                {"kind", "direct_original"},
                {"selection", "auto"},
                {"item_id", "12345"},
                {"edition_id", "ed_synthetic_123"},
                {"representation_id", "rep_synthetic_456"},
                {"byte_length", int64_t{48219384721LL}},
                {"strong_etag", "\"a13fc921b7\""},
                {"content_encoding", "identity"},
                {"media_url", std::string("https://approved-media.example/signed-resource?sig=") +
                                  kMediaSignature},
                {"expires_at", "2026-12-15T20:15:00Z"},
                {"server_time", "2026-12-15T20:00:00Z"},
                {"renewal_handle", "rh_9f3c1A7b5D2e4F6a8B0c"}}
        .dump();
}

json grantDoc() { return json::parse(grantBody()); }

json explicitGrantDoc() {
    json doc = grantDoc();
    doc["selection"] = "explicit";
    return doc;
}

json problemDoc(const char* reason, int status, bool retryable) {
    return json{{"type", std::string("/problems/direct_play/") + "problem"},
                {"title", "Direct play unavailable"},
                {"status", status},
                {"reason", reason},
                {"retryable", retryable}};
}

struct FakeEther {
    std::string capabilities = capabilitiesBody();
    ether::HttpResponse grant = reply(201, grantBody());
    ether::HttpResponse renew = reply(200, grantBody());
    std::vector<ether::HttpRequest> requests;

    ether::HttpResponse operator()(const ether::HttpRequest& request) {
        requests.push_back(request);
        if (request.url.find("/api/v2/playback/capabilities") != std::string::npos) {
            return reply(200, capabilities);
        }
        if (request.url.find("/api/v2/direct-play/grants/renew") != std::string::npos) {
            return renew;
        }
        return grant;
    }
};

struct Harness {
    FakeEther fake;
    ether::EtherSession session;

    Harness()
        : session([this](const ether::HttpRequest& request) { return fake(request); }, goodSettings()) {
        REQUIRE(session.refreshCapabilities());
    }

    ether::DirectPlayClient client() {
        return ether::DirectPlayClient(
            [this](const ether::HttpRequest& request) { return fake(request); }, session);
    }

    // Request 0 is the capability handshake; the grant call is request 1.
    const ether::HttpRequest& grantRequest() const { return fake.requests.at(1); }
};

std::string header(const ether::HttpRequest& request, const char* name) {
    const ether::ClientIdentity& id = request.identity;
    const std::string key(name);
    if (key == "Authorization")
        return id.bearerToken.empty() ? std::string() : "Bearer " + id.bearerToken;
    if (key == "X-Silo-Client") return id.client;
    if (key == "X-Silo-Device-Id") return id.deviceId;
    if (key == "X-Silo-Client-Version") return id.clientVersion;
    if (key == "X-Silo-Device-Platform") return id.devicePlatform;
    if (key == "X-Profile-Id") return id.profileId;
    if (key == "Accept-Language") return id.acceptLanguage;
    if (key == "X-Silo-Device-Name") return id.deviceName;
    const auto it = request.extraHeaders.find(key);
    return it == request.extraHeaders.end() ? std::string() : it->second;
}

std::string resultDiagnostics(const ether::DirectPlayResult& out) {
    return out.detail + "\n" + out.problem.detail + "\n" + out.problem.title + "\n" +
           out.problem.type + "\n" + ether::directPlayGrantSummary(out.grant) + "\n" +
           out.grant.mediaUrl + "\n" + out.grant.renewalHandle + "\n" + out.grant.strongEtag;
}

} // namespace

TEST_CASE("direct-play request builders emit the frozen wire shapes") {
    SUBCASE("auto") {
        const auto built = ether::buildAutoGrantRequest("install-1", "12345");
        REQUIRE(built.ok());
        const json body = json::parse(built.body);
        CHECK(body.size() == 4);
        CHECK(body.at("revision") == 1);
        CHECK(body.at("installation_id") == "install-1");
        CHECK(body.at("item_id") == "12345");
        CHECK(body.at("selection") == "auto");
        CHECK(!body.contains("file_id"));
        CHECK(!body.contains("edition_id"));
    }

    SUBCASE("explicit current scoped file offer") {
        const auto built = ether::buildExplicitFileGrantRequest("install-1", "12345", "67890");
        REQUIRE(built.ok());
        const json body = json::parse(built.body);
        CHECK(body.size() == 5);
        CHECK(body.at("revision") == 1);
        CHECK(body.at("installation_id") == "install-1");
        CHECK(body.at("item_id") == "12345");
        CHECK(body.at("selection") == "explicit");
        CHECK(body.at("file_id") == "67890");
        CHECK(!body.contains("edition_id"));
        CHECK(!body.contains("strong_etag"));
    }

    SUBCASE("exact retry/resume pinned shape") {
        const auto built = ether::buildExactPinnedGrantRequest(
            "install-1", "12345", "ed_synthetic_123", "rep_synthetic_456", 48219384721LL,
            "\"a13fc921b7\"");
        REQUIRE(built.ok());
        const json body = json::parse(built.body);
        CHECK(body.size() == 8);
        CHECK(body.at("revision") == 1);
        CHECK(body.at("installation_id") == "install-1");
        CHECK(body.at("item_id") == "12345");
        CHECK(body.at("selection") == "explicit");
        CHECK(body.at("edition_id") == "ed_synthetic_123");
        CHECK(body.at("representation_id") == "rep_synthetic_456");
        CHECK(body.at("byte_length") == 48219384721LL);
        CHECK(body.at("strong_etag") == "\"a13fc921b7\"");
        CHECK(!body.contains("file_id"));
    }

    SUBCASE("ambiguous or partial selectors are refused") {
        ether::DirectPlayGrantRequest request;
        request.itemId = "12345";
        request.selection = "explicit";
        request.fileId = "67890";
        request.editionId = "ed_1";
        request.representationId = "rep_1";
        request.byteLength = 10;
        request.strongEtag = "\"abc\"";
        const auto mixed = ether::buildGrantRequest("install-1", request);
        CHECK(mixed.error == ether::DirectPlayRequestError::AmbiguousSelection);
        CHECK(mixed.body.empty());

        request.fileId.clear();
        request.representationId.clear();
        const auto partial = ether::buildGrantRequest("install-1", request);
        CHECK(partial.error == ether::DirectPlayRequestError::MissingField);

        request.selection = "auto";
        request.editionId.clear();
        request.byteLength = 0;
        request.strongEtag.clear();
        request.fileId = "67890";
        const auto autoWithFile = ether::buildGrantRequest("install-1", request);
        CHECK(autoWithFile.error == ether::DirectPlayRequestError::AmbiguousSelection);

        request.fileId.clear();
        request.selection = "other";
        const auto badSelection = ether::buildGrantRequest("install-1", request);
        CHECK(badSelection.error == ether::DirectPlayRequestError::InvalidSelection);
    }

    SUBCASE("invalid pinned fields are refused") {
        const auto badLength = ether::buildExactPinnedGrantRequest(
            "install-1", "12345", "ed", "rep", 0, "\"tag\"");
        CHECK(badLength.error == ether::DirectPlayRequestError::InvalidByteLength);
        const auto negative = ether::buildExactPinnedGrantRequest(
            "install-1", "12345", "ed", "rep", -1, "\"tag\"");
        CHECK(negative.error == ether::DirectPlayRequestError::InvalidByteLength);
        for (const char* badTag : {"abc", "W/\"abc\"", "\"\"", "\"a b\""}) {
            const auto badEtag = ether::buildExactPinnedGrantRequest(
                "install-1", "12345", "ed", "rep", 10, badTag);
            CHECK(badEtag.error == ether::DirectPlayRequestError::InvalidStrongEtag);
        }
        CHECK(ether::buildAutoGrantRequest("", "12345").error ==
              ether::DirectPlayRequestError::MissingField);
        CHECK(ether::buildAutoGrantRequest("install-1", "").error ==
              ether::DirectPlayRequestError::MissingField);
        CHECK(ether::buildExplicitFileGrantRequest("install-1", "12345", "").error ==
              ether::DirectPlayRequestError::MissingField);
    }

    SUBCASE("renewal carries every frozen pin and selector") {
        ether::DirectPlayGrant grant;
        grant.revision = 1;
        grant.grantId = "g_synthetic_9f3c";
        grant.kind = "direct_original";
        grant.selection = "auto";
        grant.itemId = "12345";
        grant.editionId = "ed_synthetic_123";
        grant.representationId = "rep_synthetic_456";
        grant.byteLength = 48219384721LL;
        grant.strongEtag = "\"a13fc921b7\"";
        grant.contentEncoding = "identity";
        grant.renewalHandle = "rh_9f3c1A7b5D2e4F6a8B0c";
        const auto built = ether::buildRenewGrantRequest("install-1", grant);
        REQUIRE(built.ok());
        const json body = json::parse(built.body);
        CHECK(body.size() == 10);
        CHECK(body.at("revision") == 1);
        CHECK(body.at("installation_id") == "install-1");
        CHECK(body.at("grant_id") == "g_synthetic_9f3c");
        CHECK(body.at("renewal_handle") == "rh_9f3c1A7b5D2e4F6a8B0c");
        CHECK(body.at("item_id") == "12345");
        CHECK(body.at("edition_id") == "ed_synthetic_123");
        CHECK(body.at("representation_id") == "rep_synthetic_456");
        CHECK(body.at("byte_length") == 48219384721LL);
        CHECK(body.at("strong_etag") == "\"a13fc921b7\"");
        CHECK(body.at("content_encoding") == "identity");

        grant.byteLength = 0;
        CHECK(ether::buildRenewGrantRequest("install-1", grant).error ==
              ether::DirectPlayRequestError::InvalidByteLength);
        grant.byteLength = 10;
        grant.strongEtag = "a13fc921b7";
        CHECK(ether::buildRenewGrantRequest("install-1", grant).error ==
              ether::DirectPlayRequestError::InvalidStrongEtag);
        grant.strongEtag = "\"a13fc921b7\"";
        grant.contentEncoding = "gzip";
        CHECK(ether::buildRenewGrantRequest("install-1", grant).error ==
              ether::DirectPlayRequestError::InvalidContentEncoding);
        grant.contentEncoding = "identity";
        grant.renewalHandle = "short";
        CHECK(ether::buildRenewGrantRequest("install-1", grant).error ==
              ether::DirectPlayRequestError::MissingField);
        grant.renewalHandle = "rh_9f3c1A7b5D2e4F6a8B0c";
        grant.revision = 2;
        CHECK(ether::buildRenewGrantRequest("install-1", grant).error ==
              ether::DirectPlayRequestError::UnsupportedRevision);
    }
}

TEST_CASE("direct-play grant parser enforces every frozen field") {
    SUBCASE("valid grant parses exactly, including 64-bit length") {
        const auto parsed = ether::parseDirectPlayGrant(grantBody());
        REQUIRE(parsed.ok());
        const auto& grant = parsed.value;
        CHECK(grant.revision == 1);
        CHECK(grant.grantId == "g_synthetic_9f3c");
        CHECK(grant.kind == "direct_original");
        CHECK(grant.selection == "auto");
        CHECK(grant.itemId == "12345");
        CHECK(grant.editionId == "ed_synthetic_123");
        CHECK(grant.representationId == "rep_synthetic_456");
        CHECK(grant.byteLength == 48219384721LL);
        CHECK(grant.strongEtag == "\"a13fc921b7\"");
        CHECK(grant.contentEncoding == "identity");
        CHECK(grant.mediaUrl.find(kMediaSignature) != std::string::npos);
        CHECK(grant.expiresAt == "2026-12-15T20:15:00Z");
        CHECK(grant.serverTime == "2026-12-15T20:00:00Z");
        CHECK(grant.renewalHandle == "rh_9f3c1A7b5D2e4F6a8B0c");
        CHECK(ether::parseDirectPlayGrantResponse(grantBody()).ok());
    }

    SUBCASE("malformed bodies are malformed") {
        for (const char* body : {"", "{", "not json", "[]", "null", "{bad}"}) {
            CHECK(ether::parseDirectPlayGrant(body).error == ether::DirectPlayParseError::Malformed);
        }
    }

    SUBCASE("every mandatory field is required") {
        for (const char* field :
             {"revision", "grant_id", "kind", "selection", "item_id", "edition_id",
              "representation_id", "byte_length", "strong_etag", "content_encoding",
              "media_url", "expires_at", "server_time", "renewal_handle"}) {
            json doc = grantDoc();
            doc.erase(field);
            CAPTURE(field);
            CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
                  ether::DirectPlayParseError::MissingField);
        }
    }

    SUBCASE("wrong JSON types are refused") {
        json doc = grantDoc();
        doc["revision"] = "1";
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = grantDoc();
        doc["revision"] = 1.0;
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = grantDoc();
        doc["grant_id"] = 42;
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = grantDoc();
        doc["item_id"] = 12345; // must be a string, never coerced from integer
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = grantDoc();
        doc["byte_length"] = "48219384721";
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = grantDoc();
        doc["expires_at"] = 123;
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
    }

    SUBCASE("revision, kind and selection are exact") {
        json doc = grantDoc();
        doc["revision"] = 2;
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::UnsupportedVersion);
        doc = grantDoc();
        doc["kind"] = "transcode";
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::InvalidGrantKind);
        doc = grantDoc();
        doc["selection"] = "auto_or_explicit";
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::InvalidSelection);
    }

    SUBCASE("byte_length is a positive signed 64-bit integer without float conversion") {
        const int64_t big = 9007199254740993LL; // beyond exact double range
        json doc = grantDoc();
        doc["byte_length"] = big;
        const auto parsed = ether::parseDirectPlayGrant(doc.dump());
        REQUIRE(parsed.ok());
        CHECK(parsed.value.byteLength == big);

        doc = grantDoc();
        doc["byte_length"] = 48219384721.0;
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        // Raw JSON with a float spelling / exponent must be refused as well.
        std::string raw = grantBody();
        const std::string oldLength = "\"byte_length\":48219384721";
        const auto at = raw.find(oldLength);
        REQUIRE(at != std::string::npos);
        raw.replace(at, oldLength.size(), "\"byte_length\":48219384721.0");
        CHECK(ether::parseDirectPlayGrant(raw).error == ether::DirectPlayParseError::WrongType);
        raw = grantBody();
        raw.replace(raw.find(oldLength), oldLength.size(), "\"byte_length\":4.8e10");
        CHECK(ether::parseDirectPlayGrant(raw).error == ether::DirectPlayParseError::WrongType);

        for (const int64_t bad : {int64_t{0}, int64_t{-1}}) {
            doc = grantDoc();
            doc["byte_length"] = bad;
            CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
                  ether::DirectPlayParseError::InvalidByteLength);
        }
        doc = grantDoc();
        doc["byte_length"] = std::numeric_limits<int64_t>::min();
        CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
              ether::DirectPlayParseError::InvalidByteLength);
        // An unsigned JSON number above INT64_MAX is out of range.
        raw = grantBody();
        raw.replace(raw.find(oldLength), oldLength.size(),
                    "\"byte_length\":18446744073709551615");
        CHECK(ether::parseDirectPlayGrant(raw).error ==
              ether::DirectPlayParseError::InvalidByteLength);
    }

    SUBCASE("strong_etag must be an exact quoted strong HTTP entity-tag") {
        for (const char* bad : {"abc", "W/\"abc\"", "\"\"", "\"a b\"", "\"a\"b\"",
                                "\"a\nb\"", " \"abc\""}) {
            json doc = grantDoc();
            doc["strong_etag"] = bad;
            CAPTURE(bad);
            CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
                  ether::DirectPlayParseError::InvalidStrongEtag);
        }
        json doc = grantDoc();
        doc["strong_etag"] = "\"opaque!#$%&'()*+-.^_`|~\""; // valid etagc
        CHECK(ether::parseDirectPlayGrant(doc.dump()).ok());
    }

    SUBCASE("content_encoding must be identity") {
        for (const char* bad : {"gzip", "br", "deflate", "chunked", "IDENTITY"}) {
            json doc = grantDoc();
            doc["content_encoding"] = bad;
            CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
                  ether::DirectPlayParseError::InvalidContentEncoding);
        }
    }

    SUBCASE("media_url must be absolute authorized HTTPS without leaking in errors") {
        for (const char* bad : {"http://approved-media.example/x", "/relative/path",
                                "https://", "https:///path", "ftp://host/x",
                                "https://user:pass@host/x", "https://host/a b",
                                "approved-media.example/x"}) {
            json doc = grantDoc();
            doc["media_url"] = bad;
            const auto parsed = ether::parseDirectPlayGrant(doc.dump());
            CHECK(parsed.error == ether::DirectPlayParseError::InvalidMediaUrl);
            CHECK(parsed.detail.find("approved-media") == std::string::npos);
            CHECK(parsed.detail.find("user:pass") == std::string::npos);
        }
        json doc = grantDoc();
        doc["media_url"] = "HTTPS://media.example:8443/path?token=abc";
        CHECK(ether::parseDirectPlayGrant(doc.dump()).ok());
    }

    SUBCASE("timestamps are RFC 3339 UTC with expiry after server time") {
        for (const char* bad : {"2026-12-15T20:00:00", "2026-12-15 20:00:00Z",
                                "2026-12-15T20:00:00+02:00", "2026-13-01T00:00:00Z",
                                "2026-02-29T00:00:00Z", "2025-02-29T00:00:00Z",
                                "2026-12-15T24:00:00Z", "not-a-timestamp"}) {
            json doc = grantDoc();
            doc["expires_at"] = bad;
            CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
                  ether::DirectPlayParseError::InvalidTimestamp);
        }
        json equal = grantDoc();
        equal["server_time"] = "2026-12-15T20:15:00Z";
        CHECK(ether::parseDirectPlayGrant(equal.dump()).error ==
              ether::DirectPlayParseError::InvalidTimestamp);
        json earlier = grantDoc();
        earlier["server_time"] = "2026-12-15T20:15:01Z";
        CHECK(ether::parseDirectPlayGrant(earlier.dump()).error ==
              ether::DirectPlayParseError::InvalidTimestamp);

        json fractional = grantDoc();
        fractional["server_time"] = "2026-12-15T20:00:00.250Z";
        fractional["expires_at"] = "2026-12-15T20:00:00.750+00:00";
        CHECK(ether::parseDirectPlayGrant(fractional.dump()).ok());

        int64_t seconds = 0;
        CHECK(ether::parseRfc3339Utc("1970-01-01T00:00:00Z", seconds));
        CHECK(seconds == 0);
        CHECK(ether::parseRfc3339Utc("2024-02-29T12:34:56Z", seconds));
        CHECK(!ether::parseRfc3339Utc("2023-02-29T12:34:56Z", seconds));
    }

    SUBCASE("renewal_handle must look high-entropy and nonempty") {
        json empty = grantDoc();
        empty["renewal_handle"] = "";
        CHECK(ether::parseDirectPlayGrant(empty.dump()).error ==
              ether::DirectPlayParseError::MissingField);
        for (const char* bad : {"short", "aaaaaaaaaaaa", "ababababab", "123",
                                "with space", "rh_\nsecret"}) {
            json doc = grantDoc();
            doc["renewal_handle"] = bad;
            CAPTURE(bad);
            CHECK(ether::parseDirectPlayGrant(doc.dump()).error ==
                  ether::DirectPlayParseError::InvalidRenewalHandle);
        }
        json doc = grantDoc();
        doc["renewal_handle"] = "rh_opaque"; // still acceptable opaque handle
        CHECK(ether::parseDirectPlayGrant(doc.dump()).ok());
    }
}

TEST_CASE("direct-play problem reasons match the frozen status/retryable table") {
    struct Row {
        const char* reason;
        ether::DirectPlayReason code;
        int status;
        bool retryable;
    };
    const Row rows[] = {
        {"INVALID_REQUEST", ether::DirectPlayReason::InvalidRequest, 400, false},
        {"UNSUPPORTED_REVISION", ether::DirectPlayReason::UnsupportedRevision, 400, false},
        {"INVALID_SELECTION", ether::DirectPlayReason::InvalidSelection, 400, false},
        {"AUTH_REQUIRED", ether::DirectPlayReason::AuthRequired, 401, false},
        {"AUTH_REVOKED", ether::DirectPlayReason::AuthRevoked, 401, false},
        {"DIRECT_PLAY_FORBIDDEN", ether::DirectPlayReason::DirectPlayForbidden, 403, false},
        {"SCOPE_MISMATCH", ether::DirectPlayReason::ScopeMismatch, 403, false},
        {"ITEM_NOT_FOUND", ether::DirectPlayReason::ItemNotFound, 404, false},
        {"OFFER_NOT_FOUND", ether::DirectPlayReason::OfferNotFound, 404, false},
        {"GRANT_NOT_FOUND", ether::DirectPlayReason::GrantNotFound, 404, false},
        {"INSTALLATION_CHANGED", ether::DirectPlayReason::InstallationChanged, 409, false},
        {"EDITION_UNAVAILABLE", ether::DirectPlayReason::EditionUnavailable, 409, false},
        {"EDITION_CHANGED", ether::DirectPlayReason::EditionChanged, 409, false},
        {"REPRESENTATION_CHANGED", ether::DirectPlayReason::RepresentationChanged, 409, false},
        {"GRANT_SUPERSEDED", ether::DirectPlayReason::GrantSuperseded, 409, false},
        {"OFFER_EXPIRED", ether::DirectPlayReason::OfferExpired, 410, false},
        {"RENEWAL_EXPIRED", ether::DirectPlayReason::RenewalExpired, 410, false},
        {"GRANT_REVOKED", ether::DirectPlayReason::GrantRevoked, 410, false},
        {"VALIDATOR_CHANGED", ether::DirectPlayReason::ValidatorChanged, 412, false},
        {"LENGTH_CHANGED", ether::DirectPlayReason::LengthChanged, 412, false},
        {"DIRECT_ORIGINAL_UNAVAILABLE", ether::DirectPlayReason::DirectOriginalUnavailable, 422, false},
        {"IMMUTABLE_BINDING_UNAVAILABLE", ether::DirectPlayReason::ImmutableBindingUnavailable, 422, false},
        {"STRONG_ETAG_REQUIRED", ether::DirectPlayReason::StrongEtagRequired, 422, false},
        {"LENGTH_REQUIRED", ether::DirectPlayReason::LengthRequired, 422, false},
        {"IDENTITY_ENCODING_REQUIRED", ether::DirectPlayReason::IdentityEncodingRequired, 422, false},
        {"RANGE_UNSUPPORTED", ether::DirectPlayReason::RangeUnsupported, 422, false},
        {"UNTRUSTED_ORIGIN", ether::DirectPlayReason::UntrustedOrigin, 422, false},
        {"RATE_LIMITED", ether::DirectPlayReason::RateLimited, 429, true},
        {"ORIGIN_INVALID_RESPONSE", ether::DirectPlayReason::OriginInvalidResponse, 502, true},
        {"PROVIDER_UNAVAILABLE", ether::DirectPlayReason::ProviderUnavailable, 503, true},
        {"DIRECT_PLAY_UNAVAILABLE", ether::DirectPlayReason::DirectPlayUnavailable, 503, true},
        {"RESOLUTION_TIMEOUT", ether::DirectPlayReason::ResolutionTimeout, 504, true},
    };

    for (const Row& row : rows) {
        CAPTURE(row.reason);
        CHECK(std::string(ether::directPlayReasonName(row.code)) == row.reason);
        CHECK(ether::parseDirectPlayReason(row.reason) == row.code);
        CHECK(ether::directPlayReasonStatus(row.code) == row.status);
        CHECK(ether::directPlayReasonIsRetryable(row.code) == row.retryable);
        CHECK(ether::isTransientDirectPlayReason(row.code) == row.retryable);
        const auto parsed = ether::parseDirectPlayProblem(
            problemDoc(row.reason, row.status, row.retryable).dump());
        REQUIRE(parsed.ok());
        CHECK(parsed.value.reason == row.reason);
        CHECK(parsed.value.reasonCode == row.code);
        CHECK(parsed.value.status == row.status);
        CHECK(parsed.value.retryable == row.retryable);
    }

    CHECK(ether::parseDirectPlayReason("NOT_A_REASON") == ether::DirectPlayReason::Unknown);
    CHECK(std::string(ether::directPlayReasonName(ether::DirectPlayReason::Unknown)) == "UNKNOWN");
}

TEST_CASE("direct-play problem parser is strict") {
    SUBCASE("malformed bodies") {
        for (const char* body : {"", "{", "not json", "[]", "null"}) {
            CHECK(ether::parseDirectPlayProblem(body).error ==
                  ether::DirectPlayParseError::Malformed);
        }
    }

    SUBCASE("missing mandatory fields") {
        for (const char* field : {"type", "title", "status", "reason", "retryable"}) {
            json doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
            doc.erase(field);
            CAPTURE(field);
            CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
                  ether::DirectPlayParseError::MissingField);
        }
    }

    SUBCASE("unknown reason, wrong types, mismatched classification") {
        json doc = problemDoc("NOT_A_REASON", 422, false);
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::InvalidReason);

        doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["status"] = "422";
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["status"] = 422.0;
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["reason"] = 17;
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);
        doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["retryable"] = "false";
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::WrongType);

        doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["status"] = 409;
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::InvalidProblem);
        doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["retryable"] = true;
        CHECK(ether::parseDirectPlayProblem(doc.dump()).error ==
              ether::DirectPlayParseError::InvalidProblem);
    }
}

TEST_CASE("direct-play client issues auto, explicit and exact pinned grants") {
    SUBCASE("auto request/response") {
        Harness h;
        const auto out = h.client().issueAuto("12345");
        REQUIRE(out.ok);
        CHECK(out.error == ether::DirectPlayErrorKind::None);
        CHECK(out.httpStatus == 201);
        CHECK(!out.retryable);
        CHECK(out.grant.grantId == "g_synthetic_9f3c");
        CHECK(out.grant.selection == "auto");
        CHECK(out.deadline.valid);
        CHECK(h.fake.requests.size() == 2); // handshake + grants

        const ether::HttpRequest& req = h.grantRequest();
        CHECK(req.method == "POST");
        CHECK(req.url == "https://ether.local:8090/silo/api/v2/direct-play/grants");
        CHECK(header(req, "Authorization") == "Bearer SECRET-TOKEN");
        CHECK(header(req, "X-Profile-Id") == "profile-1");
        CHECK(header(req, "X-Silo-Device-Id") == "living-room-tv");
        CHECK(header(req, "Content-Type") == "application/json");
        const json body = json::parse(req.body);
        CHECK(body == json({{"revision", 1},
                            {"installation_id", "install-1"},
                            {"item_id", "12345"},
                            {"selection", "auto"}}));
    }

    SUBCASE("explicit current scoped file offer") {
        Harness h;
        json doc = explicitGrantDoc();
        h.fake.grant = reply(201, doc.dump());
        const auto out = h.client().issueExplicit("12345", "67890");
        REQUIRE(out.ok);
        CHECK(out.grant.selection == "explicit");
        const json body = json::parse(h.grantRequest().body);
        CHECK(body == json({{"revision", 1},
                            {"installation_id", "install-1"},
                            {"item_id", "12345"},
                            {"selection", "explicit"},
                            {"file_id", "67890"}}));
    }

    SUBCASE("exact retry/resume pinned shape") {
        Harness h;
        json doc = explicitGrantDoc();
        h.fake.grant = reply(201, doc.dump());
        const auto out = h.client().issueExactPinned(
            "12345", "ed_synthetic_123", "rep_synthetic_456", 48219384721LL, "\"a13fc921b7\"");
        REQUIRE(out.ok);
        const json body = json::parse(h.grantRequest().body);
        CHECK(body.size() == 8);
        CHECK(body.at("selection") == "explicit");
        CHECK(body.at("edition_id") == "ed_synthetic_123");
        CHECK(body.at("representation_id") == "rep_synthetic_456");
        CHECK(body.at("byte_length") == 48219384721LL);
        CHECK(body.at("strong_etag") == "\"a13fc921b7\"");
        CHECK(!body.contains("file_id"));
    }

    SUBCASE("response must preserve the requested binding") {
        Harness h;
        json doc = explicitGrantDoc();
        doc["edition_id"] = "ed_other";
        h.fake.grant = reply(201, doc.dump());
        const auto editionMismatch = h.client().issueExactPinned(
            "12345", "ed_synthetic_123", "rep_synthetic_456", 48219384721LL, "\"a13fc921b7\"");
        CHECK(editionMismatch.error == ether::DirectPlayErrorKind::IdentityMismatch);
        CHECK(editionMismatch.detail.find("edition_id") != std::string::npos);

        Harness h2;
        json doc2 = explicitGrantDoc();
        doc2["representation_id"] = "rep_other";
        h2.fake.grant = reply(201, doc2.dump());
        CHECK(h2.client()
                  .issueExactPinned("12345", "ed_synthetic_123", "rep_synthetic_456",
                                    48219384721LL, "\"a13fc921b7\"")
                  .error == ether::DirectPlayErrorKind::IdentityMismatch);

        Harness h3;
        json doc3 = explicitGrantDoc();
        doc3["byte_length"] = 48219384722LL;
        h3.fake.grant = reply(201, doc3.dump());
        CHECK(h3.client()
                  .issueExactPinned("12345", "ed_synthetic_123", "rep_synthetic_456",
                                    48219384721LL, "\"a13fc921b7\"")
                  .error == ether::DirectPlayErrorKind::IdentityMismatch);

        Harness h4;
        json doc4 = explicitGrantDoc();
        doc4["strong_etag"] = "\"different\"";
        h4.fake.grant = reply(201, doc4.dump());
        CHECK(h4.client()
                  .issueExactPinned("12345", "ed_synthetic_123", "rep_synthetic_456",
                                    48219384721LL, "\"a13fc921b7\"")
                  .error == ether::DirectPlayErrorKind::IdentityMismatch);

        Harness h5;
        json doc5 = grantDoc();
        doc5["selection"] = "explicit";
        h5.fake.grant = reply(201, doc5.dump());
        CHECK(h5.client().issueAuto("12345").error ==
              ether::DirectPlayErrorKind::IdentityMismatch);

        Harness h6;
        json doc6 = grantDoc();
        doc6["item_id"] = "99999";
        h6.fake.grant = reply(201, doc6.dump());
        CHECK(h6.client().issueAuto("12345").error ==
              ether::DirectPlayErrorKind::IdentityMismatch);
    }

    SUBCASE("renew posts the frozen body and requires rotation plus preserved pins") {
        Harness h;
        const auto issued = ether::parseDirectPlayGrant(grantBody());
        REQUIRE(issued.ok());
        ether::DirectPlayGrant old = issued.value;
        old.grantId = "g_old";
        old.renewalHandle = "rh_old_9f3c1A7b5D2e4F";
        old.mediaUrl = "https://approved-media.example/old?sig=old";
        json renewed = grantDoc();
        renewed["selection"] = old.selection;
        renewed["grant_id"] = "g_new";
        renewed["renewal_handle"] = "rh_new_9f3c1A7b5D2e4F";
        renewed["media_url"] = "https://approved-media.example/new?sig=new";
        h.fake.renew = reply(200, renewed.dump());

        const auto out = h.client().renew(old);
        REQUIRE(out.ok);
        CHECK(out.httpStatus == 200);
        CHECK(out.grant.grantId == "g_new");
        CHECK(out.grant.renewalHandle == "rh_new_9f3c1A7b5D2e4F");
        const ether::HttpRequest& req = h.grantRequest();
        CHECK(req.method == "POST");
        CHECK(req.url == "https://ether.local:8090/silo/api/v2/direct-play/grants/renew");
        CHECK(header(req, "Authorization") == "Bearer SECRET-TOKEN");
        CHECK(header(req, "X-Profile-Id") == "profile-1");
        CHECK(header(req, "X-Silo-Device-Id") == "living-room-tv");
        const json body = json::parse(req.body);
        CHECK(body == json({{"revision", 1},
                            {"installation_id", "install-1"},
                            {"grant_id", "g_old"},
                            {"renewal_handle", "rh_old_9f3c1A7b5D2e4F"},
                            {"item_id", "12345"},
                            {"edition_id", "ed_synthetic_123"},
                            {"representation_id", "rep_synthetic_456"},
                            {"byte_length", 48219384721LL},
                            {"strong_etag", "\"a13fc921b7\""},
                            {"content_encoding", "identity"}}));

        SUBCASE("a changed edition stops with a typed refusal") {
            Harness h2;
            json changed = renewed;
            changed["edition_id"] = "ed_other";
            h2.fake.renew = reply(200, changed.dump());
            const auto refused = h2.client().renew(old);
            CHECK(refused.error == ether::DirectPlayErrorKind::IdentityMismatch);
            CHECK(refused.detail.find("edition_id") != std::string::npos);
        }
        SUBCASE("a changed length or validator stops") {
            Harness h2;
            json changed = renewed;
            changed["byte_length"] = 1;
            h2.fake.renew = reply(200, changed.dump());
            CHECK(h2.client().renew(old).error == ether::DirectPlayErrorKind::IdentityMismatch);
            json changed2 = renewed;
            changed2["strong_etag"] = "\"other\"";
            h2.fake.renew = reply(200, changed2.dump());
            CHECK(h2.client().renew(old).error == ether::DirectPlayErrorKind::IdentityMismatch);
        }
        SUBCASE("unrotated grant_id, renewal_handle or media_url stops") {
            Harness h2;
            json sameId = renewed;
            sameId["grant_id"] = old.grantId;
            h2.fake.renew = reply(200, sameId.dump());
            CHECK(h2.client().renew(old).error == ether::DirectPlayErrorKind::IdentityMismatch);
            json sameHandle = renewed;
            sameHandle["renewal_handle"] = old.renewalHandle;
            h2.fake.renew = reply(200, sameHandle.dump());
            CHECK(h2.client().renew(old).error == ether::DirectPlayErrorKind::IdentityMismatch);
            json sameUrl = renewed;
            sameUrl["media_url"] = old.mediaUrl;
            h2.fake.renew = reply(200, sameUrl.dump());
            CHECK(h2.client().renew(old).error == ether::DirectPlayErrorKind::IdentityMismatch);
        }
    }
}

TEST_CASE("direct-play client is catalogue-only without the frozen capability") {
    SUBCASE("legacy capabilities without grants never issue") {
        FakeEther fake;
        json caps = capabilitiesDoc();
        caps.erase("direct_play_grants");
        fake.capabilities = caps.dump();
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        REQUIRE(session.refreshCapabilities());
        ether::DirectPlayClient client(
            [&fake](const ether::HttpRequest& r) { return fake(r); }, session);
        const auto out = client.issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::CapabilitiesUnsupported);
        CHECK(out.detail.find("catalogue only") != std::string::npos);
        CHECK(out.detail.find("playback/start") != std::string::npos);
        CHECK(fake.requests.size() == 1); // handshake only, no grant call
    }

    SUBCASE("missing feature is unsupported") {
        FakeEther fake;
        json caps = capabilitiesDoc();
        caps["features"] = {"playback_plan_v3"};
        fake.capabilities = caps.dump();
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        REQUIRE(session.refreshCapabilities());
        ether::DirectPlayClient client(
            [&fake](const ether::HttpRequest& r) { return fake(r); }, session);
        CHECK(client.issueExplicit("12345", "67890").error ==
              ether::DirectPlayErrorKind::CapabilitiesUnsupported);
        CHECK(fake.requests.size() == 1);
    }

    SUBCASE("unknown direct_play_grants revision is unsupported") {
        FakeEther fake;
        json caps = capabilitiesDoc();
        caps["direct_play_grants"]["revision"] = 2;
        fake.capabilities = caps.dump();
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        REQUIRE(session.refreshCapabilities());
        ether::DirectPlayClient client(
            [&fake](const ether::HttpRequest& r) { return fake(r); }, session);
        const auto out = client.issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::CapabilitiesUnsupported);
        CHECK(out.detail.find("revision 2") != std::string::npos);
        CHECK(fake.requests.size() == 1);
    }

    SUBCASE("wrong direct_play_grants type fails the handshake and never issues") {
        FakeEther fake;
        json caps = capabilitiesDoc();
        caps["direct_play_grants"] = "v1";
        fake.capabilities = caps.dump();
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        REQUIRE_FALSE(session.refreshCapabilities());
        ether::DirectPlayClient client(
            [&fake](const ether::HttpRequest& r) { return fake(r); }, session);
        CHECK(client.issueAuto("12345").error == ether::DirectPlayErrorKind::CapabilitiesUnsupported);
        CHECK(fake.requests.size() == 1);
    }

    SUBCASE("a session whose handshake never ran sends nothing") {
        FakeEther fake;
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        ether::DirectPlayClient client(
            [&fake](const ether::HttpRequest& r) { return fake(r); }, session);
        CHECK(client.issueAuto("12345").error == ether::DirectPlayErrorKind::CapabilitiesUnsupported);
        CHECK(fake.requests.empty());
    }

    SUBCASE("an expired credential refuses before issuing") {
        Harness h;
        h.fake.grant = reply(401, "");
        CHECK(h.session.getJson("/api/v2/home/sections").status == 401);
        CHECK(h.session.status().state == ether::SessionState::Expired);
        const auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::CredentialExpired);
        CHECK(!out.retryable);
        CHECK(h.fake.requests.size() == 2); // handshake + the refused GET, no grant POST
    }

    SUBCASE("local request validation refuses before sending") {
        Harness h;
        CHECK(h.client().issueAuto("").error == ether::DirectPlayErrorKind::InvalidRequest);
        CHECK(h.client().issueExplicit("12345", "").error ==
              ether::DirectPlayErrorKind::InvalidRequest);
        CHECK(h.client()
                  .issueExactPinned("12345", "ed", "rep", 0, "\"tag\"")
                  .error == ether::DirectPlayErrorKind::InvalidRequest);
        CHECK(h.fake.requests.size() == 1); // handshake only
    }
}

TEST_CASE("direct-play client maps frozen problems and HTTP failures") {
    SUBCASE("a frozen problem+json maps to its reason/status/retryability") {
        Harness h;
        h.fake.grant = reply(422, problemDoc("STRONG_ETAG_REQUIRED", 422, false).dump());
        const auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::Problem);
        CHECK(out.reason == ether::DirectPlayReason::StrongEtagRequired);
        CHECK(out.httpStatus == 422);
        CHECK(!out.retryable);
        CHECK(out.detail.find("STRONG_ETAG_REQUIRED") != std::string::npos);
        CHECK(h.fake.requests.size() == 2); // no automatic retry
    }

    SUBCASE("an explicit credential refusal expires the session but keeps the wire reason") {
        Harness h;
        h.fake.grant = reply(401, problemDoc("AUTH_REVOKED", 401, false).dump());
        auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::Problem);
        CHECK(out.reason == ether::DirectPlayReason::AuthRevoked);
        CHECK(!out.retryable);
        CHECK(h.session.status().state == ether::SessionState::Expired);
        CHECK(h.client().issueAuto("12345").error ==
              ether::DirectPlayErrorKind::CredentialExpired);
        CHECK_FALSE(h.session.refreshCapabilities());
        CHECK(h.session.getJson("/api/v2/home/sections").problem ==
              ether::ProblemFamily::Unauthorized);
        CHECK(h.fake.requests.size() == 2); // handshake + refused POST only
    }

    SUBCASE("non-auth refusals leave the session available for another exact request") {
        Harness h;
        h.fake.grant = reply(403, problemDoc("SCOPE_MISMATCH", 403, false).dump());
        const auto refused = h.client().issueAuto("12345");
        CHECK(refused.error == ether::DirectPlayErrorKind::Problem);
        CHECK(refused.reason == ether::DirectPlayReason::ScopeMismatch);
        CHECK_FALSE(refused.retryable);
        CHECK(h.session.status().state == ether::SessionState::Authenticated);
        const auto prior = ether::parseDirectPlayGrant(grantBody());
        REQUIRE(prior.ok());
        h.fake.renew = reply(410, problemDoc("GRANT_REVOKED", 410, false).dump());
        const auto revoked = h.client().renew(prior.value);
        CHECK(revoked.reason == ether::DirectPlayReason::GrantRevoked);
        CHECK_FALSE(revoked.retryable);
        CHECK(h.session.status().state == ether::SessionState::Authenticated);
        h.fake.grant = reply(201, grantBody());
        CHECK(h.client().issueAuto("12345").succeeded());
    }

    SUBCASE("temporary operational failures are retryable") {
        const struct {
            const char* reason;
            int status;
        } cases[] = {{"RATE_LIMITED", 429},
                     {"ORIGIN_INVALID_RESPONSE", 502},
                     {"PROVIDER_UNAVAILABLE", 503},
                     {"DIRECT_PLAY_UNAVAILABLE", 503},
                     {"RESOLUTION_TIMEOUT", 504}};
        for (const auto& c : cases) {
            Harness h;
            h.fake.grant = reply(c.status, problemDoc(c.reason, c.status, true).dump());
            const auto out = h.client().issueAuto("12345");
            CAPTURE(c.reason);
            CHECK(out.error == ether::DirectPlayErrorKind::Problem);
            CHECK(out.reason == ether::parseDirectPlayReason(c.reason));
            CHECK(out.retryable);
            CHECK(out.httpStatus == c.status);
        }
    }

    SUBCASE("a bare HTTP 401 requires fresh authentication") {
        Harness h;
        h.fake.grant = reply(401, "");
        const auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::CredentialExpired);
        CHECK(out.httpStatus == 401);
        CHECK(!out.retryable);

        CHECK(h.session.status().state == ether::SessionState::Expired);
        CHECK(h.client().issueAuto("12345").error ==
              ether::DirectPlayErrorKind::CredentialExpired);
        CHECK(h.fake.requests.size() == 2);
    }

    SUBCASE("non-auth HTTP failures without a frozen problem body") {
        Harness h;
        h.fake.grant = reply(403, "");
        auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::Forbidden);
        CHECK(!out.retryable);

        h.fake.grant = reply(503, "");
        out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::HttpFailure);
        CHECK(out.retryable);
        CHECK(out.httpStatus == 503);
        CHECK(h.session.status().state == ether::SessionState::Authenticated);

        h.fake.grant = reply(404, "");
        out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::HttpFailure);
        CHECK(!out.retryable);
    }

    SUBCASE("a problem status mismatching the HTTP status is not trusted") {
        Harness h;
        h.fake.grant = reply(500, problemDoc("STRONG_ETAG_REQUIRED", 422, false).dump());
        const auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::HttpFailure);
        CHECK(out.httpStatus == 500);
        CHECK(out.retryable); // HTTP 500 is a transient server failure
    }

    SUBCASE("wrong success status and malformed success bodies are contract failures") {
        Harness h;
        h.fake.grant = reply(200, grantBody()); // issue requires 201
        auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::ContractInvalid);
        CHECK(out.httpStatus == 200);

        h.fake.grant = reply(201, "not json");
        out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::ContractInvalid);
        CHECK(out.parseError == ether::DirectPlayParseError::Malformed);

        // Renew requires 200, not 201.
        {
            Harness h2;
            const auto issued = ether::parseDirectPlayGrant(grantBody());
            REQUIRE(issued.ok());
            ether::DirectPlayGrant old = issued.value;
            old.grantId = "g_old";
            old.renewalHandle = "rh_old_9f3c1A7b5D2e4F";
            old.mediaUrl = "https://approved-media.example/old?sig=old";
            json renewed = grantDoc();
            renewed["grant_id"] = "g_new";
            renewed["renewal_handle"] = "rh_new_9f3c1A7b5D2e4F";
            renewed["media_url"] = "https://approved-media.example/new?sig=new";
            h2.fake.renew = reply(201, renewed.dump());
            CHECK(h2.client().renew(old).error == ether::DirectPlayErrorKind::ContractInvalid);
        }
    }

    SUBCASE("transport failures classify timeouts/transport as retryable and cancel as terminal") {
        Harness h;
        ether::HttpResponse timeout;
        timeout.error = ether::HttpError::Timeout;
        timeout.detail = "timeout after 20 s";
        h.fake.grant = timeout;
        auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::TransportFailure);
        CHECK(out.retryable);

        ether::HttpResponse transport;
        transport.error = ether::HttpError::Transport;
        transport.detail = "connect failed";
        h.fake.grant = transport;
        out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::TransportFailure);
        CHECK(out.retryable);

        ether::HttpResponse cancelled;
        cancelled.error = ether::HttpError::Cancelled;
        cancelled.detail = "request cancelled";
        h.fake.grant = cancelled;
        out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::TransportFailure);
        CHECK(!out.retryable);
    }

    SUBCASE("no call ever targets playback/start, stop, stream or a write/cleanup route") {
        Harness h;
        const auto issued = ether::parseDirectPlayGrant(grantBody());
        REQUIRE(issued.ok());
        ether::DirectPlayGrant old = issued.value;
        old.grantId = "g_old";
        old.renewalHandle = "rh_old_9f3c1A7b5D2e4F";
        old.mediaUrl = "https://approved-media.example/old?sig=old";
        json renewed = grantDoc();
        renewed["grant_id"] = "g_new";
        renewed["renewal_handle"] = "rh_new_9f3c1A7b5D2e4F";
        renewed["media_url"] = "https://approved-media.example/new?sig=new";
        h.fake.renew = reply(200, renewed.dump());

        REQUIRE(h.client().issueAuto("12345").ok);
        // Make the second issue response explicit for exact selection.
        h.fake.grant = reply(201, explicitGrantDoc().dump());
        REQUIRE(h.client().issueExplicit("12345", "67890").ok);
        REQUIRE(h.client().issueExactPinned("12345", "ed_synthetic_123", "rep_synthetic_456",
                                            48219384721LL, "\"a13fc921b7\"")
                    .ok);
        REQUIRE(h.client().renew(old).ok);

        REQUIRE(h.fake.requests.size() == 5); // handshake + 3 issues + 1 renew
        // Request 0 is the handshake GET; every direct-play call after it is POST.
        CHECK(h.fake.requests.front().method == "GET");
        for (const ether::HttpRequest& req : h.fake.requests) {
            CHECK(req.method != "DELETE");
            CHECK(req.url.find("/api/v2/playback/start") == std::string::npos);
            CHECK(req.url.find("/api/v2/playback/stop") == std::string::npos);
            CHECK(req.url.find("/api/v2/stream/") == std::string::npos);
        }
        for (std::size_t i = 1; i < h.fake.requests.size(); ++i) {
            CHECK(h.fake.requests[i].method == "POST");
            CHECK(h.fake.requests[i].url.rfind(
                      "https://ether.local:8090/silo/api/v2/direct-play/grants", 0) == 0);
            CHECK(h.fake.requests[i].url.find("token=") == std::string::npos);
            CHECK(h.fake.requests[i].url.find("renewal_handle") == std::string::npos);
        }
    }
}

TEST_CASE("direct-play diagnostics never expose provider URLs, validators or credentials") {
    SUBCASE("a rejected media_url never echoes the URL or its query") {
        Harness h;
        json doc = grantDoc();
        doc["media_url"] = "http://provider.example/secret-path?token=" + std::string(kToken) +
                           "&sig=" + kMediaSignature;
        h.fake.grant = reply(201, doc.dump());
        const auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::ContractInvalid);
        CHECK(resultDiagnostics(out).find("provider.example") == std::string::npos);
        CHECK(resultDiagnostics(out).find(kMediaSignature) == std::string::npos);
        CHECK(resultDiagnostics(out).find(kToken) == std::string::npos);
    }

    SUBCASE("a server problem body cannot smuggle URLs or credentials into diagnostics") {
        Harness h;
        json doc = problemDoc("STRONG_ETAG_REQUIRED", 422, false);
        doc["title"] = "Direct play unavailable";
        doc["detail"] = "upstream https://provider.example/x?sig=" + std::string(kMediaSignature) +
                        " token=" + std::string(kToken);
        doc["instance"] = "urn:silo:request:abc";
        h.fake.grant = reply(422, doc.dump());
        const auto out = h.client().issueAuto("12345");
        CHECK(out.error == ether::DirectPlayErrorKind::Problem);
        CHECK(resultDiagnostics(out).find("provider.example") == std::string::npos);
        CHECK(resultDiagnostics(out).find(kMediaSignature) == std::string::npos);
        CHECK(resultDiagnostics(out).find(kToken) == std::string::npos);
        // The typed problem field is sanitized too, not only the detail line.
        CHECK(out.problem.detail.find("provider.example") == std::string::npos);
        CHECK(out.problem.detail.find("***") != std::string::npos);
    }

    SUBCASE("transport detail is redacted") {
        Harness h;
        ether::HttpResponse failed;
        failed.error = ether::HttpError::Transport;
        failed.detail = "failed: Bearer " + std::string(kToken) +
                        " at https://provider.example/x?sig=" + kMediaSignature;
        h.fake.grant = failed;
        const auto out = h.client().issueAuto("12345");
        CHECK(out.detail.find(kToken) == std::string::npos);
        CHECK(out.detail.find(kMediaSignature) == std::string::npos);
        CHECK(out.detail.find("***") != std::string::npos);
    }

    SUBCASE("redaction helpers mask URL query values, grant secrets and bearer tokens") {
        const auto parsed = ether::parseDirectPlayGrant(grantBody());
        REQUIRE(parsed.ok());
        const ether::DirectPlayGrant& grant = parsed.value;
        Harness h;
        const std::string raw = "url=" + grant.mediaUrl + " handle=" + grant.renewalHandle +
                                " etag=" + grant.strongEtag + " auth=Bearer " + kToken;
        const std::string redacted = ether::redactDirectPlayText(raw, h.session, &grant);
        CHECK(redacted.find(kMediaSignature) == std::string::npos);
        CHECK(redacted.find(grant.renewalHandle) == std::string::npos);
        CHECK(redacted.find(kToken) == std::string::npos);
        CHECK(redacted.find("a13fc921b7") == std::string::npos);
        CHECK(redacted.find("***") != std::string::npos);

        const std::string summary = ether::directPlayGrantSummary(grant);
        CHECK(summary.find(kMediaSignature) == std::string::npos);
        CHECK(summary.find(grant.renewalHandle) == std::string::npos);
        CHECK(summary.find("a13fc921b7") == std::string::npos);
        CHECK(summary.find("ed_synthetic_123") != std::string::npos);

        const std::string masked = ether::redactDirectPlayMediaUrl(grant.mediaUrl);
        CHECK(masked.find(kMediaSignature) == std::string::npos);
        CHECK(masked.find("sig=***") != std::string::npos);
        CHECK(ether::redactDirectPlayMediaUrl("https://u:p@host/x?token=abc").find("u:p") ==
              std::string::npos);
    }
}

TEST_CASE("direct-play conservative expiry deadline ignores the TV wall clock") {
    const auto parsed = ether::parseDirectPlayGrant(grantBody());
    REQUIRE(parsed.ok());
    const ether::DirectPlayGrant grant = parsed.value; // 15 minute TTL

    const auto received = std::chrono::steady_clock::time_point{} + 5000s;
    const auto deadline = ether::directPlayExpiryDeadline(grant, 2s, received);
    REQUIRE(deadline.valid);
    CHECK(deadline.remaining == 898s);
    CHECK(deadline.at == received + 898s);

    const auto zeroLatency = ether::directPlayExpiryDeadline(grant, 0s, received);
    REQUIRE(zeroLatency.valid);
    CHECK(zeroLatency.remaining == 900s);

    const auto negativeLatency = ether::directPlayExpiryDeadline(grant, -5s, received);
    REQUIRE(negativeLatency.valid);
    CHECK(negativeLatency.remaining == 900s);

    // Latency at or beyond the whole server lifetime leaves no conservative
    // deadline: the grant is treated as already expired.
    CHECK_FALSE(ether::directPlayExpiryDeadline(grant, 900s, received).valid);
    CHECK_FALSE(ether::directPlayExpiryDeadline(grant, 901s, received).valid);

    ether::DirectPlayGrant invalid = grant;
    invalid.expiresAt = "not-a-time";
    CHECK_FALSE(ether::directPlayExpiryDeadline(invalid, 0s, received).valid);
    invalid = grant;
    invalid.serverTime = "2026-12-15T20:15:00Z";
    invalid.expiresAt = "2026-12-15T20:15:00Z";
    CHECK_FALSE(ether::directPlayExpiryDeadline(invalid, 0s, received).valid);
}
