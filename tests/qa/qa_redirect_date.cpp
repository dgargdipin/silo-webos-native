#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <string>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "player/range_avio.hpp"

/// Seek on a download link that now redirects to the next episode. Both
/// files were uploaded together and share a Last-Modified date and size.
TEST_CASE("QA a shared modification date cannot authorize a different episode on seek") {
    httplib::Server server;
    server.Get("/download", [](const httplib::Request& req, httplib::Response& res) {
        const bool opening = req.get_header_value("Range").starts_with("bytes=0-");
        res.set_redirect(opening ? "/A.mkv" : "/B.mkv", 307);
    });
    server.Get(R"(/([AB])\.mkv)", [](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Last-Modified", "Tue, 05 May 2026 10:00:00 GMT");
        res.set_content(std::string(8 * 1024 * 1024, req.path.at(1)), "video/x-matroska");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();

    player::RangeAvio input;
    std::string error;
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/download";
    REQUIRE_MESSAGE(input.open(url, error), error);
    auto* io = input.context();
    uint8_t byte = 0;
    REQUIRE(avio_read(io, &byte, 1) == 1);
    REQUIRE(byte == 'A');
    constexpr int64_t offset = 6 * 1024 * 1024; // beyond the initial window and prefetch
    REQUIRE(avio_seek(io, offset, SEEK_SET) == offset);
    const int read = avio_read(io, &byte, 1);
    const std::string returned = read == 1 ? std::string(1, char(byte)) : "";
    CAPTURE(input.httpCode());
    CAPTURE(returned);
    CAPTURE(input.lastError());
    CHECK(read < 0);
}
#endif
