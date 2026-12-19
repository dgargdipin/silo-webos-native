// Frozen Ether direct-play grant v1 service wiring: capability negotiation,
// off-frame grant resolution (auto / explicit / exact pinned), single-flight
// renewal, generation/scope fencing and redaction. Zero managed calls.
#include <doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "ether/catalog.hpp"
#include "ether/direct_play.hpp"
#include "ether/session.hpp"

namespace {

using namespace std::chrono_literals;
using json = nlohmann::json;

constexpr const char* kToken = "SECRET-TOKEN-abc";
constexpr const char* kMediaSecret = "MEDIA-SIG-SECRET";
constexpr const char* kRenewHandle = "rh_9f3c1A7b5D2e4F6a8B0c";
constexpr const char* kRotatedHandle = "rh_7b2d9E4f1A6c8D3e5F0a";
constexpr const char* kItemId = "12345";

ether::HttpResponse reply(int status, std::string body) {
    ether::HttpResponse response;
    response.status = status;
    response.body = std::move(body);
    return response;
}

json legacyCaps() {
    return json{{"revision", "ether-playback-v3"},
                {"state", "available"},
                {"allowed", true},
                {"installation_id", "install-1"},
                {"protocol_versions", {3}},
                {"features", {"ether_direct_delivery_only_v1"}},
                {"deliveries", {"original_http"}}};
}

json grantCaps() {
    json doc = legacyCaps();
    doc["features"] = {"ether_direct_delivery_only_v1", "ether_direct_play_grants_v1"};
    doc["direct_play_grants"] = {{"revision", 1}};
    return doc;
}

json grantDoc(const std::string& selection = "auto", const std::string& grantId = "g_1",
              const std::string& edition = "ed_1", const std::string& rep = "rep_1",
              int64_t length = 4096, const std::string& etag = "\"etag-1\"",
              const std::string& url = std::string("https://media.example/signed-resource?sig=") +
                                       kMediaSecret,
              const std::string& handle = kRenewHandle) {
    return json{{"revision", 1},
                {"grant_id", grantId},
                {"kind", "direct_original"},
                {"selection", selection},
                {"item_id", kItemId},
                {"edition_id", edition},
                {"representation_id", rep},
                {"byte_length", length},
                {"strong_etag", etag},
                {"content_encoding", "identity"},
                {"media_url", url},
                {"expires_at", "2026-12-15T20:15:00Z"},
                {"server_time", "2026-12-15T20:00:00Z"},
                {"renewal_handle", handle}};
}

json problemDoc(const char* reason, int status, bool retryable, const char* detail = "") {
    return json{{"type", "/problems/direct_play/edition"},
                {"title", "Direct play unavailable"},
                {"status", status},
                {"reason", reason},
                {"retryable", retryable},
                {"detail", detail}};
}

struct FakeEther {
    mutable std::mutex m;
    std::string capsBody = grantCaps().dump();
    std::string homeBody = R"({"sections":[]})";
    json grant = grantDoc();
    int grantStatus = 201;
    json renew = grantDoc("auto", "g_2", "ed_1", "rep_1", 4096, "\"etag-1\"",
                          "https://media.example/rotated?sig=ROTATED-SECRET", kRotatedHandle);
    int renewStatus = 200;
    std::vector<ether::HttpRequest> requests;
    int grantPosts = 0;
    int renewPosts = 0;
    bool holdGrant = false;
    bool holdRenew = false;
    bool grantStarted = false;
    bool renewStarted = false;
    bool releaseGrant = false;
    bool releaseRenew = false;
    std::condition_variable cv;

    ether::HttpResponse operator()(const ether::HttpRequest& request) {
        {
            std::lock_guard<std::mutex> lock(m);
            requests.push_back(request);
        }
        if (request.url.find("/api/v2/playback/capabilities") != std::string::npos) {
            std::lock_guard<std::mutex> lock(m);
            return reply(200, capsBody);
        }
        if (request.url.find("/api/v2/home/capabilities") != std::string::npos)
            return reply(404, "{}");
        if (request.url.find("/api/v2/home/sections") != std::string::npos) {
            std::lock_guard<std::mutex> lock(m);
            return reply(200, homeBody);
        }
        if (request.url.find("/api/v2/direct-play/grants/renew") != std::string::npos) {
            std::unique_lock<std::mutex> lock(m);
            ++renewPosts;
            renewStarted = true;
            cv.notify_all();
            if (holdRenew)
                cv.wait_for(lock, 5s, [&] { return releaseRenew; });
            return reply(renewStatus, renew.dump());
        }
        if (request.url.find("/api/v2/direct-play/grants") != std::string::npos) {
            std::unique_lock<std::mutex> lock(m);
            ++grantPosts;
            grantStarted = true;
            cv.notify_all();
            if (holdGrant)
                cv.wait_for(lock, 5s, [&] { return releaseGrant; });
            return reply(grantStatus, grant.dump());
        }
        // Every other route is recorded; managed playback must never appear.
        return reply(404, "{}");
    }

    bool waitForGrantStarted() {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, 3s, [&] { return grantStarted; });
    }
    bool waitForRenewStarted() {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, 3s, [&] { return renewStarted; });
    }
    void releaseGrantGate() {
        std::lock_guard<std::mutex> lock(m);
        releaseGrant = true;
        cv.notify_all();
    }
    void releaseRenewGate() {
        std::lock_guard<std::mutex> lock(m);
        releaseRenew = true;
        cv.notify_all();
    }
};

ether::EtherSettings settingsFor(const char* profile) {
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.local:8090/silo";
    settings.token = kToken;
    settings.profileId = profile;
    settings.serverId = "server-1";
    settings.accountId = "account-1";
    settings.clientName = "silo-webos-native";
    settings.clientVersion = "0.1.0";
    settings.deviceId = "device-1";
    settings.deviceName = "Living Room";
    settings.devicePlatform = "webos";
    settings.language = "en-US";
    return settings;
}

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

std::optional<ether::CatalogueResult> waitDirectPlay(ether::CatalogueService& catalogue,
                                                     std::uint64_t requestId,
                                                     std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        while (auto result = catalogue.poll()) {
            if (result->kind == ether::CatalogueRequestKind::DirectPlay &&
                result->requestId == requestId)
                return result;
        }
        std::this_thread::sleep_for(2ms);
    }
    while (auto result = catalogue.poll()) {
        if (result->kind == ether::CatalogueRequestKind::DirectPlay &&
            result->requestId == requestId)
            return result;
    }
    return std::nullopt;
}

std::vector<std::string> requestUrls(const FakeEther& fake) {
    std::lock_guard<std::mutex> lock(fake.m);
    std::vector<std::string> urls;
    for (const ether::HttpRequest& request : fake.requests) urls.push_back(request.url);
    return urls;
}

void checkNoManagedCalls(const FakeEther& fake) {
    for (const std::string& url : requestUrls(fake)) {
        CHECK(url.find("/api/v2/playback/start") == std::string::npos);
        CHECK(url.find("/api/v2/playback/stop") == std::string::npos);
        CHECK(url.find("/api/v2/stream/") == std::string::npos);
        CHECK(url.find("/progress") == std::string::npos);
        CHECK(url.find("/cleanup") == std::string::npos);
    }
}

void checkNoSecrets(const std::string& text) {
    CHECK(text.find(kToken) == std::string::npos);
    CHECK(text.find(kMediaSecret) == std::string::npos);
    CHECK(text.find(kRenewHandle) == std::string::npos);
    CHECK(text.find("ROTATED-SECRET") == std::string::npos);
    CHECK(text.find("\"etag-1\"") == std::string::npos);
    CHECK(text.find("signed-resource") == std::string::npos);
    CHECK(text.find("rotated") == std::string::npos);
}

} // namespace

TEST_CASE("direct-play service: legacy/missing capability stays catalogue-only") {
    FakeEther fake;
    fake.capsBody = legacyCaps().dump();
    ether::CatalogueService catalogue;
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& r) { return fake(r); }, settingsFor("profile-a")));
    REQUIRE(waitFor([&] { return catalogue.capabilitiesKnown(); }));
    CHECK_FALSE(catalogue.directPlaySupported());
    REQUIRE(catalogue.capabilities().has_value());
    CHECK(catalogue.capabilities()->supportsDirectPlayGrants() == false);
    CHECK(catalogue.capabilities()->features.size() == 1);

    const std::uint64_t id = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(id != 0);
    const auto result = waitDirectPlay(catalogue, id);
    REQUIRE(result.has_value());
    CHECK_FALSE(result->directPlayOk);
    CHECK(result->directPlayError == ether::DirectPlayErrorKind::CapabilitiesUnsupported);
    CHECK(result->directPlayReason == ether::DirectPlayReason::UnsupportedRevision);
    CHECK(result->directPlayGrant == nullptr);
    const std::string safe = result->directPlaySafeJson();
    CHECK(safe.find("catalogue only") != std::string::npos);
    checkNoSecrets(safe);
    checkNoManagedCalls(fake);
    std::lock_guard<std::mutex> lock(fake.m);
    CHECK(fake.grantPosts == 0);
    CHECK(fake.renewPosts == 0);
}

TEST_CASE("direct-play service: negotiates grants and resolves auto/explicit/exact pinned") {
    FakeEther fake;
    ether::CatalogueService catalogue;
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& r) { return fake(r); }, settingsFor("profile-a")));
    REQUIRE(waitFor([&] { return catalogue.directPlaySupported(); }));
    CHECK(catalogue.capabilities()->installationId == "install-1");

    SUBCASE("auto request") {
        fake.grant = grantDoc("auto");
        const std::uint64_t id = catalogue.requestDirectPlayAuto(kItemId);
        REQUIRE(id != 0);
        const auto result = waitDirectPlay(catalogue, id);
        REQUIRE(result.has_value());
        REQUIRE(result->directPlayOk);
        REQUIRE(result->directPlayGrant != nullptr);
        CHECK(result->directPlayGrant->selection == "auto");
        CHECK(result->directPlayGrant->editionId == "ed_1");
        CHECK(result->directPlayGrant->representationId == "rep_1");
        CHECK(result->directPlayGrantGeneration == 1);
        CHECK(result->directPlayEtagFingerprint.size() == 16);
        const json body = json::parse(fake.requests.back().body);
        CHECK(body["revision"] == 1);
        CHECK(body["installation_id"] == "install-1");
        CHECK(body["item_id"] == kItemId);
        CHECK(body["selection"] == "auto");
        CHECK(!body.contains("file_id"));
        CHECK(fake.requests.back().method == "POST");
        CHECK(fake.requests.back().identity.bearerToken == kToken);
        CHECK(fake.requests.back().identity.profileId == "profile-a");
        CHECK(fake.requests.back().identity.deviceId == "device-1");
        CHECK(fake.requests.back().extraHeaders.at("Content-Type") == "application/json");
        checkNoSecrets(result->directPlaySafeJson());
        checkNoSecrets(result->directPlayDetail);
        CHECK(result->directPlayGrant->mediaUrl.find(kMediaSecret) != std::string::npos);
        checkNoManagedCalls(fake);
    }

    SUBCASE("explicit file offer and placeholder rejection") {
        fake.grant = grantDoc("explicit");
        const std::uint64_t id = catalogue.requestDirectPlayExplicit(kItemId, "9001");
        REQUIRE(id != 0);
        const auto result = waitDirectPlay(catalogue, id);
        REQUIRE(result.has_value());
        REQUIRE(result->directPlayOk);
        CHECK(result->directPlayGrant->selection == "explicit");
        const json body = json::parse(fake.requests.back().body);
        CHECK(body["selection"] == "explicit");
        CHECK(body["file_id"] == "9001");
        CHECK(!body.contains("edition_id"));
        CHECK(!body.contains("strong_etag"));

        const std::size_t grantsBefore = fake.grantPosts;
        for (const char* placeholder : {"", "auto", "AUTO", "placeholder", "auto:slot"}) {
            CAPTURE(placeholder);
            const bool valid = ether::isExplicitFileOffer(placeholder);
            CHECK_FALSE(valid);
            const std::uint64_t bad = catalogue.requestDirectPlayExplicit(kItemId, placeholder);
            REQUIRE(bad != 0);
            const auto refusal = waitDirectPlay(catalogue, bad);
            REQUIRE(refusal.has_value());
            CHECK_FALSE(refusal->directPlayOk);
            CHECK(refusal->directPlayGrant == nullptr);
            CHECK(refusal->directPlayError == ether::DirectPlayErrorKind::InvalidRequest);
            CHECK(refusal->directPlayReasonCode == "INVALID_REQUEST");
        }
        CHECK(fake.grantPosts == static_cast<int>(grantsBefore));
        checkNoManagedCalls(fake);
    }

    SUBCASE("exact pinned retry/resume selector never sends file_id") {
        fake.grant = grantDoc("explicit", "g_pin", "ed_pin", "rep_pin", 8192,
                              "\"pin-etag\"");
        const std::uint64_t id = catalogue.requestDirectPlayExactPinned(
            kItemId, "ed_pin", "rep_pin", 8192, "\"pin-etag\"");
        REQUIRE(id != 0);
        const auto result = waitDirectPlay(catalogue, id);
        REQUIRE(result.has_value());
        REQUIRE(result->directPlayOk);
        CHECK(result->directPlayEditionId == "ed_pin");
        CHECK(result->directPlayRepresentationId == "rep_pin");
        CHECK(result->directPlayByteLength == 8192);
        const json body = json::parse(fake.requests.back().body);
        CHECK(body["selection"] == "explicit");
        CHECK(body["edition_id"] == "ed_pin");
        CHECK(body["representation_id"] == "rep_pin");
        CHECK(body["byte_length"] == 8192);
        CHECK(body["strong_etag"] == "\"pin-etag\"");
        CHECK(!body.contains("file_id"));
        checkNoSecrets(result->directPlaySafeJson());
        checkNoManagedCalls(fake);
    }

    SUBCASE("grant refusal carries typed reason and redacted detail") {
        fake.grantStatus = 409;
        fake.grant = problemDoc(
            "EDITION_UNAVAILABLE", 409, false,
            "upstream https://provider.example/x?sig=MEDIA-SIG-SECRET token=SECRET-TOKEN-abc");
        const std::uint64_t id = catalogue.requestDirectPlayExplicit(kItemId, "9001");
        REQUIRE(id != 0);
        const auto result = waitDirectPlay(catalogue, id);
        REQUIRE(result.has_value());
        CHECK_FALSE(result->directPlayOk);
        CHECK(result->directPlayError == ether::DirectPlayErrorKind::Problem);
        CHECK(result->directPlayReason == ether::DirectPlayReason::EditionUnavailable);
        CHECK(result->directPlayReasonCode == "EDITION_UNAVAILABLE");
        CHECK(result->directPlayHttpStatus == 409);
        CHECK_FALSE(result->directPlayRetryable);
        CHECK(result->directPlayGrant == nullptr);
        CHECK(result->directPlayDetail.find(kMediaSecret) == std::string::npos);
        CHECK(result->directPlayDetail.find(kToken) == std::string::npos);
        CHECK(result->directPlayDetail.find("provider.example") == std::string::npos);
        checkNoSecrets(result->directPlaySafeJson());
        checkNoManagedCalls(fake);
    }
}

TEST_CASE("direct-play service: a credential refusal fences further traffic in its session") {
    bool cancelIntent = false;
    SUBCASE("an active viewer request gets the typed refusal") {}
    SUBCASE("Back racing the answer cancels the request, not the credential refusal") {
        cancelIntent = true;
    }

    FakeEther fake;
    fake.holdGrant = true;
    fake.grantStatus = 401;
    fake.grant = problemDoc("AUTH_REVOKED", 401, false);
    ether::CatalogueService catalogue;
    const auto transport = [&](const ether::HttpRequest& request) { return fake(request); };
    catalogue.applySession(ether::EtherSession(transport, settingsFor("profile-a")));
    REQUIRE(waitFor([&] { return catalogue.status().state == ether::CatalogueState::Loaded; }));
    const auto scope = catalogue.scope();
    const auto generation = catalogue.generation();
    REQUIRE(catalogue.directPlaySupported());

    const auto revoked = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(revoked != 0);
    REQUIRE(fake.waitForGrantStarted());
    const auto queued = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(queued != 0);
    REQUIRE(catalogue.requestDetail(kItemId) != 0);
    if (cancelIntent) catalogue.cancel(revoked);
    fake.releaseGrantGate();
    if (!cancelIntent) {
        const auto result = waitDirectPlay(catalogue, revoked);
        REQUIRE(result.has_value());
        CHECK(result->directPlayReason == ether::DirectPlayReason::AuthRevoked);
        CHECK_FALSE(result->directPlayRetryable);
    }
    REQUIRE(waitFor([&] { return catalogue.status().state == ether::CatalogueState::Unauthorized; }));
    const auto blocked = waitDirectPlay(catalogue, queued);
    REQUIRE(blocked.has_value());
    CHECK(blocked->directPlayError == ether::DirectPlayErrorKind::CredentialExpired);
    CHECK(catalogue.status().reasonCode == "AUTH_REVOKED");
    CHECK(catalogue.scope() == scope);
    CHECK(catalogue.generation() == generation);
    CHECK(catalogue.cachedHome().has_value());
    CHECK_FALSE(catalogue.directPlaySupported());
    CHECK(catalogue.requestDirectPlayAuto(kItemId) == 0);
    CHECK(catalogue.requestHome() == 0);
    CHECK(catalogue.requestDetail(kItemId) == 0);
    REQUIRE(waitFor([&] {
        while (auto result = catalogue.poll()) {
            if (result->kind == ether::CatalogueRequestKind::Detail)
                return result->state == ether::CatalogueState::Unauthorized;
        }
        return false;
    }));
    {
        std::lock_guard<std::mutex> lock(fake.m);
        CHECK(fake.grantPosts == 1);
        fake.grantStatus = 201;
        fake.grant = grantDoc();
    }
    for (const auto& url : requestUrls(fake))
        CHECK(url.find("/api/v2/catalog/items/") == std::string::npos);

    auto signedIn = settingsFor("profile-a");
    signedIn.token = "replacement-credential";
    catalogue.applySession(ether::EtherSession(transport, signedIn));
    CHECK(catalogue.scope() == scope);
    CHECK(catalogue.generation() > generation);
    REQUIRE(waitFor([&] { return catalogue.directPlaySupported(); }));
    const auto retry = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(retry != 0);
    const auto success = waitDirectPlay(catalogue, retry);
    REQUIRE(success.has_value());
    CHECK(success->directPlayOk);
    checkNoManagedCalls(fake);
}

TEST_CASE("direct-play service: a completed but undispatched grant stays private after revocation") {
    FakeEther fake;
    ether::CatalogueService catalogue;
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& request) { return fake(request); }, settingsFor("a")));
    REQUIRE(waitFor([&] { return catalogue.directPlaySupported(); }));
    const auto unpublished = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(unpublished != 0);
    REQUIRE(fake.waitForGrantStarted());
    {
        std::lock_guard<std::mutex> lock(fake.m);
        fake.grantStatus = 401;
        fake.grant = problemDoc("AUTH_REVOKED", 401, false);
    }
    const auto revoked = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(revoked != 0);
    REQUIRE(waitFor([&] { return catalogue.status().state == ether::CatalogueState::Unauthorized; }));
    const auto blocked = waitDirectPlay(catalogue, unpublished);
    REQUIRE(blocked.has_value());
    CHECK_FALSE(blocked->directPlayOk);
    CHECK(blocked->directPlayGrant == nullptr);
    CHECK(blocked->directPlayError == ether::DirectPlayErrorKind::CredentialExpired);
    const auto refused = waitDirectPlay(catalogue, revoked);
    REQUIRE(refused.has_value());
    CHECK(refused->directPlayReason == ether::DirectPlayReason::AuthRevoked);
}

TEST_CASE("direct-play service: a late auth refusal cannot poison a replacement credential") {
    FakeEther oldServer;
    oldServer.holdGrant = true;
    oldServer.grantStatus = 401;
    oldServer.grant = problemDoc("AUTH_REVOKED", 401, false);
    FakeEther newServer;
    ether::CatalogueService catalogue;
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& request) { return oldServer(request); }, settingsFor("a")));
    REQUIRE(waitFor([&] { return catalogue.status().state == ether::CatalogueState::Loaded; }));
    const auto original = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(original != 0);
    REQUIRE(oldServer.waitForGrantStarted());
    const auto oldScope = catalogue.scope();
    auto signedIn = settingsFor("a");
    signedIn.token = "new-token-same-scope";
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& request) { return newServer(request); }, signedIn));
    oldServer.releaseGrantGate();
    CHECK(catalogue.scope() == oldScope);
    REQUIRE(waitFor([&] { return catalogue.status().state == ether::CatalogueState::Loaded; }));
    CHECK(catalogue.directPlaySupported());
    while (auto result = catalogue.poll()) CHECK(result->requestId != original);
    const auto id = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(id != 0);
    const auto result = waitDirectPlay(catalogue, id);
    REQUIRE(result.has_value());
    CHECK(result->directPlayOk);
}

TEST_CASE("direct-play service: scope/profile change fences late grants") {
    FakeEther fake;
    fake.holdGrant = true;
    ether::CatalogueService catalogue;
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& r) { return fake(r); }, settingsFor("profile-a")));
    REQUIRE(waitFor([&] { return catalogue.directPlaySupported(); }));

    const std::uint64_t id = catalogue.requestDirectPlayAuto(kItemId);
    REQUIRE(id != 0);
    REQUIRE(fake.waitForGrantStarted());
    const std::uint64_t oldGeneration = catalogue.generation();
    const std::string oldScope = catalogue.scope().key();

    // Profile/scope switch cancels queued/in-flight work and bumps generation.
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& r) { return fake(r); }, settingsFor("profile-b")));
    CHECK(catalogue.generation() > oldGeneration);
    CHECK(catalogue.scope().key() != oldScope);

    // Release the old request late: its answer must never land.
    fake.releaseGrantGate();
    REQUIRE(waitFor([&] { return fake.grantPosts >= 1; }));
    REQUIRE(waitFor([&] { return catalogue.directPlaySupported(); }));
    CHECK(catalogue.capabilities()->installationId == "install-1");
    for (int i = 0; i < 50; ++i) {
        while (auto result = catalogue.poll()) {
            const bool staleDirectPlay =
                result->kind == ether::CatalogueRequestKind::DirectPlay &&
                result->requestId == id;
            CHECK_FALSE(staleDirectPlay);
            if (result->kind == ether::CatalogueRequestKind::DirectPlay)
                CHECK(result->scopeKey == catalogue.scope().key());
        }
        std::this_thread::sleep_for(2ms);
    }
    // A logout/empty credential also cancels and fences the scope.
    ether::EtherSettings loggedOut = settingsFor("profile-b");
    loggedOut.token.clear();
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& r) { return fake(r); }, loggedOut));
    CHECK_FALSE(catalogue.directPlaySupported());
    CHECK(catalogue.requestDirectPlayAuto(kItemId) == 0);
    checkNoManagedCalls(fake);
}

TEST_CASE("direct-play service: renewal is single-flight and rotates generation") {
    FakeEther fake;
    ether::CatalogueService catalogue;
    catalogue.applySession(ether::EtherSession(
        [&](const ether::HttpRequest& r) { return fake(r); }, settingsFor("profile-a")));
    REQUIRE(waitFor([&] { return catalogue.directPlaySupported(); }));

    const auto parsed = ether::parseDirectPlayGrant(grantDoc("auto").dump());
    REQUIRE(parsed.ok());
    const ether::DirectPlayGrant oldGrant = parsed.value;

    fake.holdRenew = true;
    const std::uint64_t first = catalogue.requestDirectPlayRenew(7, 1, oldGrant);
    REQUIRE(first != 0);
    REQUIRE(fake.waitForRenewStarted());
    // Duplicate while the same (attempt, oldGrantGeneration) is in flight
    // returns the same request id and never issues a second transport call.
    const std::uint64_t second = catalogue.requestDirectPlayRenew(7, 1, oldGrant);
    CHECK(second == first);
    {
        std::lock_guard<std::mutex> lock(fake.m);
        CHECK(fake.renewPosts == 1);
    }
    // A different generation is a distinct key (not coalesced with the old).
    const std::uint64_t other = catalogue.requestDirectPlayRenew(7, 2, oldGrant);
    CHECK(other != 0);
    CHECK(other != first);

    fake.releaseRenewGate();
    const auto result = waitDirectPlay(catalogue, first);
    REQUIRE(result.has_value());
    REQUIRE(result->directPlayOk);
    REQUIRE(result->directPlayGrant != nullptr);
    CHECK(result->directPlayAttempt == 7);
    CHECK(result->directPlayOldGeneration == 1);
    CHECK(result->directPlayGrantGeneration == 2);
    CHECK(result->directPlayGrant->grantId == "g_2");
    CHECK(result->directPlayGrant->editionId == "ed_1");
    CHECK(result->directPlayGrant->representationId == "rep_1");
    CHECK(result->directPlayGrant->byteLength == 4096);
    CHECK(result->directPlayGrant->strongEtag == "\"etag-1\"");
    CHECK(result->directPlayGrant->contentEncoding == "identity");
    CHECK(result->directPlayGrant->renewalHandle == kRotatedHandle);
    checkNoSecrets(result->directPlaySafeJson());
    checkNoSecrets(result->directPlayDetail);
    const auto otherResult = waitDirectPlay(catalogue, other);
    REQUIRE(otherResult.has_value());
    CHECK(otherResult->directPlayOk);
    {
        std::lock_guard<std::mutex> lock(fake.m);
        // Both distinct keys ran exactly once each; duplicate never dispatched.
        CHECK(fake.renewPosts == 2);
        CHECK(fake.requests.back().body.find("\"grant_id\":\"g_1\"") != std::string::npos);
        CHECK(fake.requests.back().body.find("\"renewal_handle\":\"rh_9f3c1A7b5D2e4F6a8B0c\"") !=
              std::string::npos);
    }
    checkNoManagedCalls(fake);
}
