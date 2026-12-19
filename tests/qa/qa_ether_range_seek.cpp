#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <atomic>
#include <string>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "player/range_avio.hpp"

/// Jump to the final act of an Ether original. A cache sends the previous
/// window with its own Content-Range and appends the requested range too.
/// A valid ETag for the film cannot prove where these bytes belong.
TEST_CASE("QA an Ether seek refuses contradictory byte offsets") {
    constexpr int window = 2 * 1024 * 1024;
    const auto film = std::string(window, 'A') + std::string(window, 'B') +
                      std::string(window, 'C') + std::string(window, 'D');
    std::atomic<int> conflicts{0};
    httplib::Server server;
    server.Get("/film", [&](const auto&, auto& response) {
        response.set_header("ETag", "\"original\"");
        response.set_content(film, "video/x-matroska");
    });
    server.set_post_routing_handler([&](const auto& request, auto& response) {
        if (request.get_param_value("sig") != "stale" ||
            request.get_header_value("Range") != "bytes=6291456-8388607") return;
        const auto requested = response.get_header_value("Content-Range");
        response.headers.erase("Content-Range");
        response.set_header("Content-Range", "bytes 4194304-6291455/8388608");
        response.set_header("Content-Range", requested);
        response.body = film.substr(2 * window, window);
        ++conflicts;
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    using Reader = player::RangeAvio;
    for (const std::string sig : {"control", "stale"}) {
        Reader::GrantExpectations grant;
        grant.editionId = "theatrical";
        grant.representationId = "original";
        grant.strongEtag = "\"original\"";
        grant.byteLength = film.size();
        grant.mediaUrl = "http://127.0.0.1:" + std::to_string(port) + "/film?sig=" + sig;
        Reader input;
        std::string error;
        REQUIRE_MESSAGE(input.open(grant.mediaUrl, error, Reader::RangePolicy::Strict, &grant),
                        error);
        REQUIRE(input.grantVerified());
        auto* io = input.context();
        uint8_t byte = 0;
        REQUIRE(avio_read(io, &byte, 1) == 1);
        REQUIRE(byte == 'A');
        REQUIRE(avio_seek(io, 3 * window, SEEK_SET) == 3 * window);
        const int count = avio_read(io, &byte, 1);
        const std::string returned = count == 1 ? std::string(1, char(byte)) : "";
        CAPTURE(input.httpCode());
        CAPTURE(input.lastError());
        CAPTURE(returned);
        if (sig == "control") REQUIRE(returned == "D");
        else {
            REQUIRE(conflicts.load() > 0);
            CHECK(count < 0);
        }
    }
}
#endif
