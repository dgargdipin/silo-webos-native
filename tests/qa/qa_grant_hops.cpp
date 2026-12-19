#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <atomic>
#include <string>
#include <thread>

#include <httplib/httplib.h>

#include "player/range_avio.hpp"

/// An Ether media origin redirects through a second, unapproved origin
/// which sends the player back to the original file with a fresh signature.
/// Check each hop even when the final URL and validators look right.
TEST_CASE("QA a matching Ether destination cannot excuse an untrusted redirect hop") {
    httplib::Server origin, other;
    const int port = origin.bind_to_any_port("127.0.0.1");
    const int otherPort = other.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    REQUIRE(otherPort > 0);
    const auto base = "http://127.0.0.1:" + std::to_string(port) + "/film.mkv?sig=";
    const auto detour = "http://127.0.0.1:" + std::to_string(otherPort) + "/redirect";
    constexpr int size = 2 * 1024 * 1024;
    std::atomic<int> visits{0};
    other.Get("/redirect", [&](const auto&, auto& response) {
        ++visits;
        response.set_redirect(base + "fresh", 307);
    });
    origin.Get("/film.mkv", [&](const auto& request, auto& response) {
        if (request.get_param_value("sig") == "old") {
            response.set_redirect(detour, 307);
            return;
        }
        response.set_header("ETag", "\"cut-A\"");
        response.set_content(std::string(size, 'A'), "video/x-matroska");
    });
    const auto listen = [](std::stop_token stop, httplib::Server* server) {
        std::stop_callback shutdown(stop, [server] { server->stop(); });
        server->listen_after_bind();
    };
    std::jthread a(listen, &origin), b(listen, &other);
    origin.wait_until_ready();
    other.wait_until_ready();

    using Reader = player::RangeAvio;
    Reader::GrantExpectations grant;
    grant.editionId = "original";
    grant.representationId = "cut-A";
    grant.byteLength = size;
    grant.strongEtag = "\"cut-A\"";
    grant.mediaUrl = base + "fresh";
    std::string error;
    {
        Reader control;
        REQUIRE_MESSAGE(control.open(grant.mediaUrl, error, Reader::RangePolicy::Strict, &grant),
                        error);
        REQUIRE(control.grantVerified());
        REQUIRE(visits.load() == 0);
    }
    grant.mediaUrl = base + "old";
    Reader reader;
    const bool opened = reader.open(grant.mediaUrl, error, Reader::RangePolicy::Strict, &grant);
    CAPTURE(error);
    CAPTURE(reader.httpCode());
    CAPTURE(reader.grantVerified());
    CHECK(visits.load() == 0);
    CHECK_FALSE(opened);
}
#endif
