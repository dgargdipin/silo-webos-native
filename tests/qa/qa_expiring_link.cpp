#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <atomic>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <httplib/httplib.h>

#include "player/demuxer.hpp"

/// A signed link expires after the film has started. A rejected refill must
/// surface as HTTP 403, never clean EOF that could retire the resume point.
TEST_CASE("QA a signed link expiring during playback is a read error") {
    // Leave media beyond both the initial 2 MiB range and its read-ahead.
    std::ifstream file(SILO_FIXTURE_DIR "/chapter-fixture.mkv", std::ios::binary);
    REQUIRE(file.good());
    const std::string movie(std::istreambuf_iterator<char>{file}, {});
    std::atomic<bool> expired{false};
    std::atomic<int> denials{0};
    httplib::Server server;
    server.Get("/movie.mkv", [&](const auto&, auto& response) {
        if (expired.load()) {
            ++denials;
            response.status = 403;
            return;
        }
        response.set_content(movie, "video/x-matroska");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread listener([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    player::Demuxer demux;
    std::string error;
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/movie.mkv?sig=QA_EXPIRES";
    const bool opened = demux.openUrl(url, error);
    player::Packet packet;
    int packets = 0;
    while (opened && packets < 20000 && demux.readNext(packet)) {
        ++packets;
        expired = true;
    }
    server.stop();
    listener.join();
    REQUIRE_MESSAGE(opened, error);
    REQUIRE(packets > 0);
    REQUIRE(packets < 20000);
    REQUIRE(denials.load() > 0);
    CAPTURE(packets);
    CAPTURE(demux.error());
    CHECK_FALSE(demux.eof());
    CHECK(demux.errorClass() == player::DemuxError::Read);
    CHECK(demux.error().find("403") != std::string::npos);
    CHECK(demux.error().find("QA_EXPIRES") == std::string::npos);
}
#endif
