#include <doctest.h>

#include <fstream>
#include <iterator>
#include <string>

#include "ether/playback.hpp"

/// Sign in successfully, let the grant expire before Play, then retry the
/// original. A 401 on playback/start must invalidate the cached sign-in.
TEST_CASE("QA Ether expires the session when Play gets a 401") {
    std::ifstream file(SILO_FIXTURE_DIR "/ether/playback-capabilities.json");
    REQUIRE(file.good());
    const std::string capabilities(std::istreambuf_iterator<char>{file}, {});
    int posts = 0;
    ether::Transport transport = [&](const ether::HttpRequest& request) {
        ether::HttpResponse reply;
        if (request.method == "GET") {
            reply.status = 200;
            reply.body = capabilities;
        } else {
            REQUIRE(request.method == "POST");
            REQUIRE(request.url.ends_with("/api/v2/playback/start"));
            ++posts;
            reply.status = 401;
            reply.error = ether::HttpError::Status;
        }
        return reply;
    };
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.test";
    settings.deviceId = "living-room-tv";
    settings.token = "qa-expired";
    ether::EtherSession session(transport, settings);
    REQUIRE(session.refreshCapabilities());
    REQUIRE(session.status().state == ether::SessionState::Authenticated);
    ether::EtherPlaybackResolver resolver(transport, session);
    const auto play = resolver.resolveOriginal({.fileId = "9001", .attemptId = "qa-play"});
    REQUIRE(posts == 1);
    REQUIRE(play.kind == ether::PlaybackKind::Expired);
    CAPTURE(std::string(ether::playbackKindName(play.kind)));
    CAPTURE(session.description());
    CHECK(session.status().state == ether::SessionState::Expired);
    const auto retry = resolver.resolveOriginal({.fileId = "9001", .attemptId = "qa-retry"});
    CHECK(retry.kind == ether::PlaybackKind::Expired);
    CHECK(posts == 1);
}
