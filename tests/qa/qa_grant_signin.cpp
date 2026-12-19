#include <doctest.h>

#include <fstream>
#include <string>

#include <nlohmann/json.hpp>

#include "ether/direct_play.hpp"

/// Sign in, then revoke this TV's credential before the viewer selects
/// the original. Press Play again without signing in a second time.
TEST_CASE("QA a revoked Ether direct play grant ends the authenticated session") {
    std::ifstream file(SILO_FIXTURE_DIR "/ether/playback-capabilities.json");
    REQUIRE(file.good());
    auto caps = nlohmann::json::parse(file);
    caps["features"].push_back("ether_direct_delivery_only_v1");
    caps["features"].push_back("ether_direct_play_grants_v1");
    caps["direct_play_grants"] = {{"revision", 1}};
    int posts = 0;
    ether::Transport transport = [&](const ether::HttpRequest& request) {
        ether::HttpResponse reply;
        if (request.method == "GET") {
            REQUIRE(request.url.ends_with("/playback/capabilities"));
            reply.status = 200;
            reply.body = caps.dump();
        } else {
            REQUIRE(request.method == "POST");
            REQUIRE(request.url.ends_with("/api/v2/direct-play/grants"));
            REQUIRE(nlohmann::json::parse(request.body).at("file_id") == "9001");
            ++posts;
            reply.status = 401;
            reply.error = ether::HttpError::Status;
            reply.contentType = "application/problem+json";
            reply.body = R"({"type":"about:blank","title":"Sign in again",
                            "status":401,"reason":"AUTH_REVOKED","retryable":false})";
        }
        return reply;
    };
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.test";
    settings.deviceId = "qa-tv";
    settings.token = "qa-revoked";
    ether::EtherSession session(transport, settings);
    REQUIRE(session.refreshCapabilities());
    REQUIRE(session.status().state == ether::SessionState::Authenticated);
    ether::DirectPlayClient client(transport, session);
    const std::string item = "00000000000000010000000000002a2f";
    const auto answer = client.issueExplicit(item, "9001");
    REQUIRE(posts == 1);
    REQUIRE(answer.httpStatus == 401);
    REQUIRE(answer.reason == ether::DirectPlayReason::AuthRevoked);
    REQUIRE_FALSE(answer.retryable);
    CAPTURE(answer.detail);
    CAPTURE(session.description());
    CHECK(session.status().state == ether::SessionState::Expired);
    const auto again = client.issueExplicit(item, "9001");
    CHECK_FALSE(again.succeeded());
    CHECK(posts == 1);
}
