#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include <httplib/httplib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "player/range_avio.hpp"

/// A CDN briefly returns a 503 page larger than the last few bytes of
/// a download. Retry the final range and deliver the real ending intact.
TEST_CASE("QA a temporary 503 page cannot cost the final range of a download") {
    constexpr int window = 2 * 1024 * 1024;
    constexpr int tail = 512;
    const auto movie = std::string(window, 'A') + std::string(tail, 'B');
    const std::string range = "bytes=" + std::to_string(window) + "-" +
                              std::to_string(movie.size() - 1);
    for (int pageBytes : {128, 4096}) {
        std::atomic<int> attempts{0};
        httplib::Server server;
        server.Get("/film", [&](const auto& req, auto& res) {
            if (req.get_header_value("Range") == range && ++attempts == 1) {
                res.status = 503;
                return;
            }
            res.set_header("ETag", "\"qa-original\"");
            res.set_content(movie, "video/x-matroska");
        });
        // An error page is a whole document. Attach it after httplib has
        // applied the requested byte offsets to successful media responses.
        server.set_post_routing_handler([&](const auto&, auto& res) {
            if (res.status != 503) return;
            res.headers.erase("Content-Length");
            res.set_header("Content-Length", std::to_string(pageBytes));
            res.set_content(std::string(pageBytes, 'E'), "text/html");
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
        const auto uri = "http://127.0.0.1:" + std::to_string(port) + "/film?sig=QA_ONLY";
        REQUIRE_MESSAGE(input.open(uri, error), error);
        std::vector<uint8_t> bytes(window);
        REQUIRE(avio_read(input.context(), bytes.data(), window) == window);
        REQUIRE(bytes.back() == 'A');
        const int read = avio_read(input.context(), bytes.data(), tail);
        CAPTURE(pageBytes);
        CAPTURE(range);
        CAPTURE(attempts.load());
        CAPTURE(input.httpCode());
        CAPTURE(input.lastError());
        REQUIRE(attempts.load() >= 1);
        CHECK(read == tail);
        if (read == tail) CHECK(std::string(bytes.begin(), bytes.begin() + read) == movie.substr(window));
    }
}
#endif
