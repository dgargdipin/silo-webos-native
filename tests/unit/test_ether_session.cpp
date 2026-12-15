#include <doctest.h>

#include <filesystem>
#include <string>
#include <vector>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "ether/session.hpp"

namespace {

using json = nlohmann::json;

// A fake transport: records the request it was handed and answers with
// `answer`. Nothing here touches the network.
ether::HttpResponse reply(int status, std::string body) {
    ether::HttpResponse response;
    response.status = status;
    response.body = std::move(body);
    return response;
}

ether::HttpResponse failed(const char* name, std::string detail) {
    ether::HttpResponse response;
    // Mirror the named HttpError without string parsing in production code.
    response.error = std::string(name) == "Cancelled" ? ether::HttpError::Cancelled
                                                      : ether::HttpError::Transport;
    response.detail = std::move(detail);
    return response;
}

struct FakeTransport {
    std::vector<ether::HttpRequest> requests;
    ether::HttpResponse answer;

    ether::HttpResponse operator()(const ether::HttpRequest& request) {
        requests.push_back(request);
        return answer;
    }
};

ether::EtherSettings goodSettings() {
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.local:8090/silo";
    settings.token = "SECRET-TOKEN";
    settings.profileId = "profile-1";
    settings.clientName = "silo-native";
    settings.clientVersion = "0.1.0";
    settings.deviceId = "device-1";
    settings.deviceName = "Living Room";
    settings.devicePlatform = "webos";
    settings.language = "en-US";
    return settings;
}

// GET /api/v2/playback/capabilities (§4), shaped exactly as the server sends it.
std::string capabilitiesBody(std::vector<int> protocolVersions = {3}, bool allowed = true,
                             std::vector<std::string> deliveries = {"original_http",
                                                                    "server_transcode_hls",
                                                                    "server_remux_hls"}) {
    return json{{"revision", "ether-playback-v3"},
                {"state", allowed ? "available" : "not_configured"},
                {"allowed", allowed},
                {"installation_id", "install-1"},
                {"protocol_versions", protocolVersions},
                {"features", {"playback_plan_v3"}},
                {"deliveries", deliveries}}
        .dump();
}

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

} // namespace

TEST_CASE("m4 ether settings validation") {
    SUBCASE("http and https are accepted") {
        const auto check = ether::checkSettings({.baseUrl = "http://host:8090"});
        CHECK(check.ok);
        CHECK(check.normalizedBaseUrl == "http://host:8090");
    }

    SUBCASE("a deployment prefix is preserved") {
        const auto check = ether::checkSettings({.baseUrl = "https://host:8090/silo/"});
        CHECK(check.ok);
        CHECK(check.normalizedBaseUrl == "https://host:8090/silo");
    }

    SUBCASE("repeated trailing slashes collapse") {
        CHECK(ether::checkSettings({.baseUrl = "https://host//"}).normalizedBaseUrl == "https://host");
        CHECK(ether::checkSettings({.baseUrl = "https://host/silo///"}).normalizedBaseUrl ==
              "https://host/silo");
    }

    SUBCASE("scheme case and surrounding whitespace are normalized") {
        const auto check = ether::checkSettings({.baseUrl = "  HTTPS://Host:8090/Silo  "});
        CHECK(check.ok);
        CHECK(check.normalizedBaseUrl == "https://Host:8090/Silo");
    }

    SUBCASE("a scheme other than http/https is refused") {
        for (const char* url : {"ftp://host", "file:///media/usb", "smb://host/share", "host:8090"}) {
            const auto check = ether::checkSettings({.baseUrl = url});
            CHECK_MESSAGE(!check.ok, url);
            CHECK(!check.reason.empty());
        }
        CHECK(ether::checkSettings({.baseUrl = "ftp://host"}).reason.find("scheme") != std::string::npos);
    }

    SUBCASE("an empty or host-less base URL is refused") {
        CHECK(!ether::checkSettings({}).ok);
        CHECK(!ether::checkSettings({.baseUrl = "   "}).ok);
        CHECK(!ether::checkSettings({.baseUrl = "https://"}).ok);
        CHECK(!ether::checkSettings({.baseUrl = "https:///silo"}).ok);
    }

    SUBCASE("userinfo, query and fragment are refused") {
        CHECK(!ether::checkSettings({.baseUrl = "https://alice:s3cret@host"}).ok);
        CHECK(!ether::checkSettings({.baseUrl = "https://host/silo?x=1"}).ok);
        CHECK(!ether::checkSettings({.baseUrl = "https://host/silo#top"}).ok);
    }
}

TEST_CASE("m4 ether session starts Configured or Unconfigured") {
    FakeTransport fake;
    fake.answer = reply(200, capabilitiesBody());

    SUBCASE("default settings are Unconfigured with a reason") {
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); });
        CHECK(session.status().state == ether::SessionState::Unconfigured);
        CHECK(!session.status().reason.empty());
        CHECK(session.refreshCapabilities() == false);
        CHECK(fake.requests.empty()); // nothing is sent on an empty base URL
    }

    SUBCASE("valid settings are Configured without a handshake") {
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        CHECK(session.status().state == ether::SessionState::Configured);
        CHECK(session.status().reason.empty());
        CHECK(fake.requests.empty());
    }

    SUBCASE("applying bad settings drops the previous capabilities") {
        ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                    goodSettings());
        REQUIRE(session.refreshCapabilities());
        REQUIRE(session.capabilities().allowed);
        session.applySettings({.baseUrl = "smb://host/share"});
        CHECK(session.status().state == ether::SessionState::Unconfigured);
        CHECK(session.capabilities().installationId.empty());
    }
}

TEST_CASE("m4 ether capabilities handshake") {
    FakeTransport fake;
    fake.answer = reply(200, capabilitiesBody());
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    REQUIRE(session.refreshCapabilities());
    CHECK(session.status().state == ether::SessionState::Authenticated);
    CHECK(session.status().reason.empty());
    CHECK(session.capabilities().allowed);
    CHECK(session.capabilities().installationId == "install-1");
    CHECK(session.capabilities().protocolVersions == std::vector<int>{3});

    REQUIRE(fake.requests.size() == 1);
    const ether::HttpRequest& request = fake.requests.front();
    CHECK(request.method == "GET"); // §4 registers the handshake as a GET
    CHECK(request.url == "https://ether.local:8090/silo/api/v2/playback/capabilities");
    CHECK(header(request, "Authorization") == "Bearer SECRET-TOKEN");
    CHECK(header(request, "X-Profile-Id") == "profile-1");
    CHECK(header(request, "X-Silo-Client") == "silo-native");
    CHECK(header(request, "X-Silo-Client-Version") == "0.1.0");
    CHECK(header(request, "X-Silo-Device-Id") == "device-1");
    CHECK(header(request, "X-Silo-Device-Name") == "Living Room");
    CHECK(header(request, "X-Silo-Device-Platform") == "webos");
    CHECK(header(request, "Accept-Language") == "en-US");
}

TEST_CASE("m4 ether handshake refuses an unsupported playback protocol") {
    FakeTransport fake;
    fake.answer = reply(200, capabilitiesBody({2}));
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    CHECK(session.refreshCapabilities() == false);
    CHECK(session.status().state == ether::SessionState::Failed);
    CHECK(session.status().reason.find("unsupported_version") != std::string::npos);
    CHECK(session.status().reason.find("protocol 3") != std::string::npos);
    CHECK(session.capabilities().installationId.empty());
}

TEST_CASE("m4 ether handshake refuses a server that cannot serve the original file") {
    FakeTransport fake;
    fake.answer = reply(200, capabilitiesBody({3}, true, {"server_transcode_hls"}));
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    CHECK(session.refreshCapabilities() == false);
    CHECK(session.status().state == ether::SessionState::Failed);
    CHECK(session.status().reason.find("not_original_quality") != std::string::npos);
}

TEST_CASE("m4 ether handshake maps a refused credential to Expired") {
    FakeTransport fake;
    fake.answer = reply(401, "");
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    CHECK(session.refreshCapabilities() == false);
    CHECK(session.status().state == ether::SessionState::Expired);
    CHECK(session.status().reason.find("401") != std::string::npos);
    // No silent retry, and certainly not one with an emptied token.
    CHECK(fake.requests.size() == 1);
    CHECK(header(fake.requests.front(), "Authorization") == "Bearer SECRET-TOKEN");
}

TEST_CASE("m4 ether classifies a 401 the real client reports as an HTTP status error") {
    // Astra 2026-12-13 P1: performance reports a non-2xx as HttpError::Status
    // with the status still set. A 401 reached the generic transport branch and
    // the session never became Expired.
    FakeTransport fake;
    fake.answer = reply(401, "");
    fake.answer.error = ether::HttpError::Status;
    fake.answer.problem = ether::ProblemFamily::Unauthorized;
    fake.answer.detail = "status 401";
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    CHECK(session.refreshCapabilities() == false);
    CHECK(session.status().state == ether::SessionState::Expired);
    CHECK(session.status().reason.find("401") != std::string::npos);
    CHECK(fake.requests.size() == 1); // still no retry

    SUBCASE("getJson marks the credential Expired through the same error path") {
        FakeTransport other;
        other.answer = reply(401, R"({"title":"Unauthorized","status":401})");
        other.answer.error = ether::HttpError::Status;
        other.answer.problem = ether::ProblemFamily::Unauthorized;
        ether::EtherSession routed([&other](const ether::HttpRequest& r) { return other(r); },
                                   goodSettings());

        CHECK(routed.getJson("/api/v2/home/sections").status == 401);
        CHECK(routed.status().state == ether::SessionState::Expired);
        CHECK(other.requests.size() == 1);
    }
}

TEST_CASE("m4 ether handshake never sends an empty credential") {
    FakeTransport fake;
    fake.answer = reply(200, capabilitiesBody());
    ether::EtherSettings settings = goodSettings();
    settings.token.clear();
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); }, settings);

    CHECK(session.status().state == ether::SessionState::Configured); // settings are still valid
    CHECK(session.refreshCapabilities() == false);
    CHECK(session.status().state == ether::SessionState::Failed);
    CHECK(session.status().reason.find("bearer token") != std::string::npos);
    CHECK(fake.requests.empty());
}

TEST_CASE("m4 ether handshake classifies transport, HTTP and contract failures") {
    FakeTransport fake;
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    SUBCASE("the transport never reached the server") {
        fake.answer = failed("Transport", "connect timed out");
        CHECK(session.refreshCapabilities() == false);
        CHECK(session.status().state == ether::SessionState::Failed);
        CHECK(session.status().reason.find("connect timed out") != std::string::npos);
    }

    SUBCASE("the server is unavailable") {
        fake.answer = reply(503, R"({"type":"https://siloserver.org/docs/api/v2/problems/unavailable",)"
                                R"("title":"Unavailable","status":503,"detail":"broker unavailable"})");
        CHECK(session.refreshCapabilities() == false);
        CHECK(session.status().state == ether::SessionState::Failed);
        CHECK(session.status().reason.find("503") != std::string::npos);
        CHECK(session.status().reason.find("broker unavailable") != std::string::npos);
    }

    SUBCASE("the server reports playback not configured") {
        fake.answer = reply(200, capabilitiesBody({3}, false));
        CHECK(session.refreshCapabilities() == false);
        CHECK(session.status().state == ether::SessionState::Failed);
        CHECK(session.status().reason.find("not_configured") != std::string::npos);
    }

    SUBCASE("the body is not a capabilities document") {
        fake.answer = reply(200, "not json");
        CHECK(session.refreshCapabilities() == false);
        CHECK(session.status().state == ether::SessionState::Failed);
        CHECK(session.status().reason.find("malformed") != std::string::npos);
    }
}

TEST_CASE("m4 ether session redacts the token everywhere") {
    FakeTransport fake;
    // A transport error is free text: it can echo the URL it tried.
    fake.answer = failed("Transport",
                         "failed: Bearer SECRET-TOKEN at "
                         "https://ether.local/api/v2/stream/x?token=SECRET-TOKEN");
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    CHECK(session.refreshCapabilities() == false);
    CHECK(session.status().reason.find("SECRET-TOKEN") == std::string::npos);
    CHECK(session.status().reason.find("***") != std::string::npos);
    CHECK(session.description().find("SECRET-TOKEN") == std::string::npos);
    CHECK(session.description() == "Ether https://ether.local:8090/silo state=Failed");

    CHECK(session.redacted("Authorization: Bearer SECRET-TOKEN") == "Authorization: Bearer ***");
    CHECK(session.redacted("/api/v2/stream/x?token=SECRET-TOKEN&range=0") ==
          "/api/v2/stream/x?token=***&range=0");
    CHECK(session.redacted("/api/v2/stream/x?token=SECRET-TOKEN") == "/api/v2/stream/x?token=***");
    CHECK(session.redacted("no credential here") == "no credential here");

    // A one-character token must still terminate and be replaced.
    ether::EtherSettings shortToken = goodSettings();
    shortToken.token = "*";
    ether::EtherSession small([&fake](const ether::HttpRequest& r) { return fake(r); }, shortToken);
    CHECK(small.redacted("a*b") == "a***b");
}

TEST_CASE("m4 ether getJson is a transport passthrough") {
    FakeTransport fake;
    fake.answer = reply(200, R"({"api_major":2})");
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());

    const ether::HttpResponse response =
        session.getJson("/api/v2/system/info", {{"X-Request-Id", "r-1"}});
    CHECK(response.status == 200);
    CHECK(response.body == R"({"api_major":2})");
    REQUIRE(fake.requests.size() == 1);
    CHECK(fake.requests.front().url == "https://ether.local:8090/silo/api/v2/system/info");
    CHECK(header(fake.requests.front(), "Authorization") == "Bearer SECRET-TOKEN");
    CHECK(header(fake.requests.front(), "X-Request-Id") == "r-1");

    SUBCASE("an absolute URL is refused so the base URL cannot be bypassed") {
        const ether::HttpResponse refused = session.getJson("https://elsewhere/api/v2/system/info");
        CHECK(refused.status == 0);
        CHECK(refused.error != ether::HttpError::Ok);
        CHECK(!refused.detail.empty());
        CHECK(fake.requests.size() == 1);
    }

    SUBCASE("an unconfigured session sends nothing") {
        ether::EtherSession unconfigured([&fake](const ether::HttpRequest& r) { return fake(r); });
        const ether::HttpResponse refused = unconfigured.getJson("/api/v2/system/info");
        CHECK(refused.status == 0);
        CHECK(fake.requests.size() == 1); // only the configured call above reached the transport
    }

    SUBCASE("a 401 on any route marks the credential Expired") {
        fake.answer = reply(401, "");
        CHECK(session.getJson("/api/v2/home/sections").status == 401);
        CHECK(session.status().state == ether::SessionState::Expired);
        CHECK(session.status().reason.find("401") != std::string::npos);
        CHECK(fake.requests.size() == 2); // the call above plus this one, no retry
    }
}

TEST_CASE("m4 ether settings file persists under the state directory and defaults absent fields") {
    namespace fs = std::filesystem;
    const fs::path path = fs::temp_directory_path() /
                          ("silo-ether-settings-" + std::to_string(::getpid()) + ".json");
    std::error_code ec;
    fs::remove(path, ec);

    ether::EtherSettings defaults;
    defaults.clientName = "silo-webos-native";
    defaults.clientVersion = "0.1.0";
    defaults.devicePlatform = "webos";
    // A missing file is the honest unconfigured state, not an error.
    const ether::SettingsLoad absent = ether::loadSettingsFile(path.string(), defaults);
    REQUIRE(absent.ok);
    CHECK_FALSE(absent.present);
    CHECK(absent.settings.baseUrl.empty());
    CHECK(absent.settings.clientName == "silo-webos-native");

    ether::EtherSettings saved = goodSettings();
    saved.serverId = "server-1";
    saved.accountId = "account-1";
    std::string error;
    REQUIRE(ether::saveSettingsFile(path.string(), saved, error));
    const ether::SettingsLoad loaded = ether::loadSettingsFile(path.string(), defaults);
    REQUIRE(loaded.ok);
    CHECK(loaded.present);
    CHECK(loaded.settings.baseUrl == saved.baseUrl);
    CHECK(loaded.settings.token == saved.token);
    CHECK(loaded.settings.profileId == saved.profileId);
    CHECK(loaded.settings.serverId == "server-1");
    CHECK(loaded.settings.accountId == "account-1");
    CHECK(loaded.settings.deviceId == saved.deviceId);
    fs::remove(path, ec);
}

TEST_CASE("m4 ether getJson carries a cancellation token to the transport") {
    FakeTransport fake;
    fake.answer = reply(200, "{}");
    ether::EtherSession session([&fake](const ether::HttpRequest& r) { return fake(r); },
                                goodSettings());
    std::stop_source stop;
    stop.request_stop();
    session.getJson("/api/v2/home/sections", {}, stop.get_token());
    REQUIRE(fake.requests.size() == 1);
    CHECK(fake.requests.front().cancel.stop_requested());
}

TEST_CASE("m4 ether settings round-trip through JSON") {
    const ether::EtherSettings settings = goodSettings();
    const ether::SettingsLoad loaded = ether::settingsFromJson(ether::settingsToJson(settings));
    REQUIRE(loaded.ok);
    CHECK(loaded.settings.baseUrl == settings.baseUrl);
    CHECK(loaded.settings.token == settings.token);
    CHECK(loaded.settings.profileId == settings.profileId);
    CHECK(loaded.settings.serverId == settings.serverId);
    CHECK(loaded.settings.accountId == settings.accountId);
    CHECK(loaded.settings.clientName == settings.clientName);
    CHECK(loaded.settings.clientVersion == settings.clientVersion);
    CHECK(loaded.settings.deviceId == settings.deviceId);
    CHECK(loaded.settings.deviceName == settings.deviceName);
    CHECK(loaded.settings.devicePlatform == settings.devicePlatform);
    CHECK(loaded.settings.language == settings.language);

    const ether::SettingsLoad empty = ether::settingsFromJson(json::object());
    REQUIRE(empty.ok);
    CHECK(empty.settings.baseUrl.empty());
    CHECK(!ether::checkSettings(empty.settings).ok);

    const ether::SettingsLoad wrongType = ether::settingsFromJson(json{{"base_url", 42}});
    CHECK(!wrongType.ok);
    CHECK(wrongType.reason.find("base_url") != std::string::npos);

    const ether::SettingsLoad notObject = ether::settingsFromJson(json::array());
    CHECK(!notObject.ok);
}
