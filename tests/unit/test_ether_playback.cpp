// ER lane: original-file resolution against POST /api/v2/playback/start
// (docs/ether/api.md §6). Every case here is a behaviour the server can
// actually produce, captured in tests/fixtures/ether/ or mutated from it the
// way Astra mutated the original plan to expose the P0 identity finding.
#include <doctest.h>

#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ether/playback.hpp"
#include "ether/session.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

using json = nlohmann::json;

std::string fixture(const char* name) {
    for (const std::string& base :
         {std::string(SILO_FIXTURE_DIR) + "/ether", std::string("tests/fixtures/ether"),
          std::string("/src/tests/fixtures/ether")}) {
        std::ifstream file(base + "/" + name);
        if (file) {
            std::ostringstream body;
            body << file.rdbuf();
            return body.str();
        }
    }
    return {};
}

std::string mustFixture(const char* name) {
    const std::string body = fixture(name);
    REQUIRE_MESSAGE(!body.empty(), "missing fixture ", name);
    return body;
}

ether::HttpResponse reply(int status, std::string body) {
    ether::HttpResponse response;
    response.status = status;
    response.body = std::move(body);
    return response;
}

constexpr const char* kToken = "SECRET-TOKEN";

ether::EtherSettings goodSettings() {
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.local:8090/silo";
    settings.token = kToken;
    settings.profileId = "profile-1";
    settings.clientName = "silo-native";
    settings.clientVersion = "0.1.0";
    // The sanitized plan's stream carries this device id (§6.3).
    settings.deviceId = "living-room-tv";
    settings.deviceName = "Living Room";
    settings.devicePlatform = "webos";
    settings.language = "en-US";
    return settings;
}

// GET /api/v2/playback/capabilities (§4), shaped as the server sends it.
std::string capabilitiesBody() {
    return json{{"revision", "ether-playback-v3"},
                {"state", "available"},
                {"allowed", true},
                {"installation_id", "install-1"},
                {"protocol_versions", {3}},
                {"features", {"playback_plan_v3"}},
                {"deliveries", {"original_http", "server_transcode_hls", "server_remux_hls"}}}
        .dump();
}

// Answers the handshake and the start call from one place and records every
// request, so a test can also assert that nothing was sent.
struct FakeEther {
    std::string capabilities = capabilitiesBody();
    ether::HttpResponse start = reply(201, mustFixture("playback-start-original.json"));
    std::vector<ether::HttpRequest> requests;

    ether::HttpResponse operator()(const ether::HttpRequest& request) {
        requests.push_back(request);
        if (request.url.find("/api/v2/playback/capabilities") != std::string::npos) {
            return reply(200, capabilities);
        }
        return start;
    }
};

struct Harness {
    FakeEther fake;
    ether::EtherSession session;

    Harness()
        : session([this](const ether::HttpRequest& request) { return fake(request); }, goodSettings()) {
        REQUIRE(session.refreshCapabilities());
    }

    void answer(int status, const json& document) { fake.start = reply(status, document.dump()); }

    ether::OriginalPlayback resolve(const ether::PlaybackStart& start) {
        ether::EtherPlaybackResolver resolver(
            [this](const ether::HttpRequest& request) { return fake(request); }, session);
        return resolver.resolveOriginal(start);
    }
};

// The request a real caller sends for the sanitized item-detail offer (§5.3).
ether::PlaybackStart originalStart() {
    ether::PlaybackStart start;
    start.itemId = "content-1";
    start.fileId = "9001";
    start.attemptId = "attempt-1";
    return start;
}

json originalPlan() { return json::parse(mustFixture("playback-start-original.json")); }

std::string header(const ether::HttpRequest& request, const char* name) {
    const ether::ClientIdentity& identity = request.identity;
    const std::string key(name);
    if (key == "Authorization")
        return identity.bearerToken.empty() ? std::string() : "Bearer " + identity.bearerToken;
    if (key == "X-Silo-Client") return identity.client;
    if (key == "X-Silo-Device-Id") return identity.deviceId;
    if (key == "X-Silo-Client-Version") return identity.clientVersion;
    if (key == "X-Silo-Device-Platform") return identity.devicePlatform;
    if (key == "X-Profile-Id") return identity.profileId;
    if (key == "Accept-Language") return identity.acceptLanguage;
    if (key == "X-Silo-Device-Name") return identity.deviceName;
    return {};
}

// Every string a diagnostic could carry; the raw URI is deliberately excluded
// because it belongs to the player only.
std::string diagnostics(const ether::OriginalPlayback& out) {
    return out.uri + "\n" + out.sessionId + "\n" + out.reason + "\n" +
           (out.expiresAt ? *out.expiresAt : std::string()) + "\n" +
           (out.releaseBinding ? *out.releaseBinding : std::string());
}

} // namespace

TEST_CASE("m4 ether original playback resolves the sanitized original plan") {
    Harness h;
    const ether::OriginalPlayback out = h.resolve(originalStart());

    REQUIRE(out.playable());
    CHECK(out.kind == ether::PlaybackKind::Playable);
    CHECK(out.sessionId == "3f1c8a52-9d4e-4b17-8a61-0c5e2b7d94aa");
    CHECK(out.rawUri ==
          "https://ether.local:8090/silo/api/v2/stream/3f1c8a52-9d4e-4b17-8a61-0c5e2b7d94aa");
    CHECK(out.uri == out.rawUri); // no query value to redact in an original plan
    CHECK(out.headersForStream.at("X-Silo-Device-Id") == "living-room-tv");
    // §9 states no link expiry, and Astra proved the echoed ids are not a
    // concrete release binding: both stay explicitly unknown.
    CHECK(!out.expiresAt.has_value());
    CHECK(!out.releaseBinding.has_value());
    CHECK(out.reason.empty());

    // §6.1 request: the handshake values plus the original-only delivery context.
    REQUIRE(h.fake.requests.size() == 2); // handshake + start, nothing else
    const ether::HttpRequest& start = h.fake.requests.back();
    CHECK(start.method == "POST");
    CHECK(start.url == "https://ether.local:8090/silo/api/v2/playback/start");
    CHECK(header(start, "Authorization") == "Bearer SECRET-TOKEN");
    CHECK(header(start, "X-Silo-Device-Id") == "living-room-tv");
    CHECK(header(start, "X-Profile-Id") == "profile-1");
    CHECK(header(start, "X-Silo-Client") == "silo-native");
    CHECK(header(start, "X-Silo-Device-Platform") == "webos");
    CHECK(header(start, "Accept-Language") == "en-US");

    const json body = json::parse(start.body);
    CHECK(body.at("protocol_version") == 3);
    CHECK(body.at("installation_id") == "install-1");
    CHECK(body.at("playback_attempt_id") == "attempt-1");
    CHECK(body.at("file_id") == "9001");
    CHECK(body.at("start_position") == doctest::Approx(0));
    const json deliveries = body.at("client_playback_context").at("deliveries");
    CHECK(deliveries.at("original_http").at("enabled") == true);
    CHECK(deliveries.at("original_http").at("supported_on_device") == true);
    CHECK(!deliveries.contains("hls")); // §6.1: a direct-play client omits hls
}

TEST_CASE("m4 ether original playback refuses a substituted media file") {
    SUBCASE("a different effective_media_file_id") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["effective_media_file_id"] = "9002";
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::IdentityMismatch);
        CHECK(!out.playable());
        CHECK(out.rawUri.empty()); // nothing for the player to open
        CHECK(out.reason.find("9002") != std::string::npos);
        CHECK(out.reason.find("9001") != std::string::npos);
    }

    SUBCASE("a different requested echo") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["requested_media_file_id"] = "9000";
        h.answer(201, document);

        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::IdentityMismatch);
    }

    SUBCASE("a different source media file") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["source"]["media_file_id"] = "9003";
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::IdentityMismatch);
        CHECK(out.reason.find("9003") != std::string::npos);
    }

    SUBCASE("a plan that echoes no file id at all") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"].erase("effective_media_file_id");
        h.answer(201, document);

        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Malformed);
    }
}

TEST_CASE("m4 ether original playback refuses another session's stream") {
    SUBCASE("a stream URL of a different session") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["stream"]["url"] =
            "/api/v2/stream/00000000-0000-4000-8000-000000000000";
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::IdentityMismatch);
        CHECK(out.reason.find("00000000-0000-4000-8000-000000000000") != std::string::npos);
        CHECK(out.rawUri.empty());
    }

    SUBCASE("a stream URL that carries no single session segment") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["stream"]["url"] =
            "/api/v2/stream/3f1c8a52-9d4e-4b17-8a61-0c5e2b7d94aa/extra";
        h.answer(201, document);

        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Malformed);
    }
}

TEST_CASE("m4 ether original playback refuses a nested protocol 2 plan") {
    SUBCASE("the nested plan version is 2") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["protocol_version"] = 2;
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Malformed);
        CHECK(out.reason.find("protocol_version") != std::string::npos);
        CHECK(out.reason.find("not 3") != std::string::npos);
        CHECK(!out.playable());
    }

    SUBCASE("the whole document is version 2") {
        Harness h;
        h.fake.start = reply(201, mustFixture("playback-start-protocol-2.json"));

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Malformed);
        CHECK(out.reason.find("unsupported_version") != std::string::npos);
    }

    SUBCASE("the nested plan carries no version") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"].erase("protocol_version");
        h.answer(201, document);

        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Malformed);
    }
}

TEST_CASE("m4 ether original playback requires the stream device header") {
    SUBCASE("the plan carries no stream headers") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["stream"]["headers"] = json::object();
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Malformed);
        CHECK(out.reason.find("X-Silo-Device-Id") != std::string::npos);
        CHECK(out.headersForStream.empty());
    }

    SUBCASE("the stream is bound to another device") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["stream"]["headers"]["X-Silo-Device-Id"] = "other-tv";
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::IdentityMismatch);
        CHECK(out.reason.find("other-tv") != std::string::npos);
    }
}

TEST_CASE("m4 ether original playback refuses remux and transcode instead of substituting") {
    SUBCASE("a remux-only answer") {
        Harness h;
        h.fake.start = reply(201, mustFixture("playback-start-remux-only.json"));

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Unavailable);
        CHECK(out.reason.find("server_remux_hls") != std::string::npos); // the server's own reason
        CHECK(out.rawUri.empty());
        CHECK(out.sessionId.empty());
        CHECK(!out.playable());
    }

    SUBCASE("a transcode-only answer") {
        Harness h;
        h.fake.start = reply(201, mustFixture("playback-start-transcode-only.json"));

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Unavailable);
        CHECK(out.reason.find("server_transcode_hls") != std::string::npos);
        CHECK(out.rawUri.empty());
    }

    SUBCASE("an adaptation_unavailable outcome") {
        Harness h;
        h.answer(200, json{{"outcome", "adaptation_unavailable"},
                           {"terminal", {{"reason", "no_route"}, {"message", "no route"}, {"retryable", false}}}});

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Unavailable);
        CHECK(out.reason.find("adaptation_unavailable") != std::string::npos);
        CHECK(out.rawUri.empty());
    }
}

TEST_CASE("m4 ether original playback classifies server and transport failures") {
    SUBCASE("a 401 is Expired") {
        Harness h;
        h.fake.start = reply(401, "");
        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Expired);
        CHECK(out.reason.find("401") != std::string::npos);
    }

    SUBCASE("a 401 reported as HttpError::Status is Expired too") {
        Harness h;
        h.fake.start = reply(401, "");
        h.fake.start.error = ether::HttpError::Status;
        h.fake.start.problem = ether::ProblemFamily::Unauthorized;
        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Expired);
    }

    SUBCASE("a 503 is retryable") {
        Harness h;
        h.fake.start = reply(503, "");
        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Retryable);
        CHECK(out.reason.find("503") != std::string::npos);
    }

    SUBCASE("a 409 installation change is retryable once") {
        Harness h;
        h.fake.start = reply(409, "");
        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Retryable);
    }

    SUBCASE("a 422 is unavailable, not retryable") {
        Harness h;
        h.fake.start = reply(422, "Playback unavailable");
        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Unavailable);
    }

    SUBCASE("a 404 expired source offer is unavailable") {
        Harness h;
        h.fake.start = reply(404, "");
        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Unavailable);
    }

    SUBCASE("a 403 profile mismatch is a malformed request") {
        Harness h;
        h.fake.start = reply(403, "");
        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Malformed);
    }

    SUBCASE("a transport failure is retryable") {
        Harness h;
        h.fake.start = ether::HttpResponse{};
        h.fake.start.error = ether::HttpError::Timeout;
        h.fake.start.detail = "timeout after 20 s";
        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Retryable);
        CHECK(out.reason.find("timeout") != std::string::npos);
    }

    SUBCASE("a body that is not the documented document is malformed") {
        Harness h;
        h.answer(201, json{{"outcome", "playable"}});
        CHECK(h.resolve(originalStart()).kind == ether::PlaybackKind::Malformed);
    }
}

TEST_CASE("m4 ether original playback keeps credentials out of diagnostics") {
    SUBCASE("a signed stream URL is redacted for diagnostics") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["stream"]["url"] =
            "/api/v2/stream/3f1c8a52-9d4e-4b17-8a61-0c5e2b7d94aa?token=SECRET-TOKEN&sig=abc123";
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        REQUIRE(out.playable());
        // The player keeps the raw URI; every diagnostic string loses both values.
        CHECK(out.rawUri.find("token=SECRET-TOKEN") != std::string::npos);
        CHECK(out.uri.find("token=***") != std::string::npos);
        CHECK(out.uri.find("sig=***") != std::string::npos);
        CHECK(diagnostics(out).find(kToken) == std::string::npos);
        CHECK(diagnostics(out).find("abc123") == std::string::npos);
        CHECK(diagnostics(out).find("token=SECRET-TOKEN") == std::string::npos);
    }

    SUBCASE("a refusal reason that quotes the URL is redacted too") {
        Harness h;
        json document = originalPlan();
        document["playback_plan"]["stream"]["url"] =
            "/api/v2/stream/?token=SECRET-TOKEN&sig=abc123";
        h.answer(201, document);

        const ether::OriginalPlayback out = h.resolve(originalStart());
        CHECK(out.kind == ether::PlaybackKind::Malformed);
        CHECK(out.reason.find("***") != std::string::npos);
        CHECK(diagnostics(out).find(kToken) == std::string::npos);
        CHECK(diagnostics(out).find("abc123") == std::string::npos);
    }
}

TEST_CASE("m4 ether original playback sends nothing when the request cannot be formed") {
    SUBCASE("an item without a file id") {
        Harness h;
        ether::PlaybackStart start;
        start.attemptId = "attempt-1";
        CHECK(h.resolve(start).kind == ether::PlaybackKind::Malformed);
        CHECK(h.fake.requests.size() == 1); // the handshake only
    }

    SUBCASE("an empty playback attempt id") {
        Harness h;
        ether::PlaybackStart start;
        start.fileId = "9001";
        CHECK(h.resolve(start).kind == ether::PlaybackKind::Malformed);
        CHECK(h.fake.requests.size() == 1);
    }

    SUBCASE("a negative or non-finite start position") {
        Harness h;
        ether::PlaybackStart start;
        start.fileId = "9001";
        start.attemptId = "attempt-1";
        start.startPositionSeconds = -1;
        CHECK(h.resolve(start).kind == ether::PlaybackKind::Malformed);
        start.startPositionSeconds = std::numeric_limits<double>::quiet_NaN();
        CHECK(h.resolve(start).kind == ether::PlaybackKind::Malformed);
        CHECK(h.fake.requests.size() == 1);
    }

    SUBCASE("a session whose capabilities handshake never ran") {
        FakeEther fake;
        ether::EtherSession session([&fake](const ether::HttpRequest& request) { return fake(request); },
                                    goodSettings());
        ether::EtherPlaybackResolver resolver(
            [&fake](const ether::HttpRequest& request) { return fake(request); }, session);
        ether::PlaybackStart start;
        start.fileId = "9001";
        start.attemptId = "attempt-1";

        const ether::OriginalPlayback out = resolver.resolveOriginal(start);
        CHECK(out.kind == ether::PlaybackKind::Malformed);
        CHECK(out.reason.find("installation_id") != std::string::npos);
        CHECK(fake.requests.empty());
    }

    SUBCASE("an https-less session") {
        ether::EtherSettings settings = goodSettings();
        settings.baseUrl = "smb://nas/media";
        FakeEther fake;
        ether::EtherSession session([&fake](const ether::HttpRequest& request) { return fake(request); },
                                    settings);
        ether::EtherPlaybackResolver resolver(
            [&fake](const ether::HttpRequest& request) { return fake(request); }, session);
        ether::PlaybackStart start;
        start.fileId = "9001";
        start.attemptId = "attempt-1";

        CHECK(resolver.resolveOriginal(start).kind == ether::PlaybackKind::Malformed);
        CHECK(fake.requests.empty());
    }
}
