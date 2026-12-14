#include <doctest.h>

#include <fstream>
#include <iterator>
#include <string>

#include <nlohmann/json.hpp>

// The opt-in target links the Ether session and contract, but omits the resolver.
#include "ether/playback.cpp"

namespace {
std::string etherReply(const char* name) {
    std::ifstream file(std::string(SILO_FIXTURE_DIR "/ether/") + name);
    REQUIRE(file.good());
    return std::string(std::istreambuf_iterator<char>{file}, {});
}
} // namespace

/// Retry an Ether original that could not be verified. Cleanup receives the
/// previous stop's acknowledgement. Only this attempt's stop can be confirmed.
TEST_CASE("QA Ether cannot confirm cleanup using a previous stop ID") {
    const auto capabilities = etherReply("playback-capabilities.json");
    const auto plan = etherReply("playback-start-original.json");
    std::string sent;
    const std::string returned = "qa-previous";
    ether::Transport transport = [&](const ether::HttpRequest& request) {
        ether::HttpResponse reply;
        reply.status = 200;
        if (request.method == "GET") {
            reply.body = capabilities;
        } else if (request.method == "POST") {
            reply.status = 201;
            reply.body = plan;
        } else if (request.method == "DELETE") {
            sent = nlohmann::json::parse(request.body).at("stop_id").get<std::string>();
            reply.body = nlohmann::json{{"outcome", "stopped"}, {"stop_id", returned}}.dump();
        }
        return reply;
    };
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.example";
    settings.deviceId = "living-room-tv";
    settings.token = "qa-only-token";
    ether::EtherSession session(transport, settings);
    REQUIRE_MESSAGE(session.refreshCapabilities(), session.status().reason);
    ether::EtherPlaybackResolver resolver(transport, session);
    const auto result = resolver.resolveOriginal({.fileId = "9001", .attemptId = "qa-retry"});
    REQUIRE_MESSAGE(result.kind == ether::PlaybackKind::Unverified, result.reason);
    REQUIRE(sent == "qa-retry");
    CAPTURE(sent);
    CAPTURE(returned);
    CAPTURE(result.cleanup);
    CHECK(result.cleanup.find("confirmed stopped") == std::string::npos);
}
