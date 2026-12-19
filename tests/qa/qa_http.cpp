#include <doctest.h>

#include <string>

#include "media/redact.hpp"

/// A viewer shares an open-error log for a signed movie link with a year in parentheses.
TEST_CASE("QA signed query after a movie year stays private in error text") {
    const std::string url = "https://cdn.example/Movie.(2025).mkv?sig=QA_ONLY_SIGNATURE";
    REQUIRE(media::redactUri(url).find("QA_ONLY_SIGNATURE") == std::string::npos);
    const auto line = media::redactText("open failed for " + url + " (retrying)");
    CAPTURE(line);
    CHECK(line.find("QA_ONLY_SIGNATURE") == std::string::npos);
}

#ifdef SILO_HAVE_LIBCURL
#include <fstream>
#include <iterator>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "ether/session.hpp"
#include "player/range_avio.hpp"

namespace {
struct Loopback {
    httplib::Server server;
    std::thread worker;

    std::string start() {
        const int port = server.bind_to_any_port("127.0.0.1");
        REQUIRE(port > 0);
        worker = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
        return "http://127.0.0.1:" + std::to_string(port);
    }

    ~Loopback() {
        server.stop();
        if (worker.joinable()) worker.join();
    }
};
} // namespace

/// A viewer returns to Ether after sign-in expires and opens Home on the TV.
TEST_CASE("QA Ether expires an authenticated session on a real HTTP 401") {
    std::ifstream file(SILO_FIXTURE_DIR "/ether/playback-capabilities.json");
    REQUIRE(file.good());
    const std::string capabilities(std::istreambuf_iterator<char>{file}, {});
    Loopback host;
    host.server.Get("/api/v2/playback/capabilities", [&](const auto&, auto& res) {
        res.set_content(capabilities, "application/json");
    });
    host.server.Get("/api/v2/home/sections", [](const auto&, auto& res) { res.status = 401; });
    ether::EtherSettings settings;
    settings.baseUrl = host.start();
    settings.token = "qa-viewer";
    ether::EtherSession session([](const auto& req) { return ether::perform(req); }, settings);
    REQUIRE(session.refreshCapabilities());
    REQUIRE(session.status().state == ether::SessionState::Authenticated);

    const auto response = session.getJson("/api/v2/home/sections");
    REQUIRE(response.status == 401);
    REQUIRE(response.problem == ether::ProblemFamily::Unauthorized);
    CAPTURE(response.status);
    CAPTURE(session.description());
    CHECK(session.status().state == ether::SessionState::Expired);
}

/// A viewer seeks on a download link. The redirect now points at another file of
/// the same size, whose ETag has never been observed on the original file.
TEST_CASE("QA a late ETag cannot authorize a different redirect target on seek") {
    Loopback host;
    host.server.Get("/download", [](const httplib::Request& req, httplib::Response& res) {
        const bool first = req.get_header_value("Range").starts_with("bytes=0-");
        res.set_redirect(first ? "/cut-a.mkv" : "/cut-b.mkv", 307);
    });
    // Let httplib apply the actual requested byte range to each full body.
    host.server.Get("/cut-a.mkv", [](const auto&, auto& res) {
        res.set_content(std::string(8 * 1024 * 1024, 'A'), "video/x-matroska");
    });
    host.server.Get("/cut-b.mkv", [](const auto&, auto& res) {
        res.set_header("ETag", "\"cut-b\"");
        res.set_content(std::string(8 * 1024 * 1024, 'B'), "video/x-matroska");
    });
    player::RangeAvio input;
    std::string error;
    REQUIRE_MESSAGE(input.open(host.start() + "/download", error), error);
    auto* io = input.context();
    uint8_t byte = 0;
    REQUIRE(avio_read(io, &byte, 1) == 1);
    REQUIRE(byte == 'A');
    constexpr int64_t offset = 6 * 1024 * 1024; // beyond the initial window and prefetch
    REQUIRE(avio_seek(io, offset, SEEK_SET) == offset);
    const int count = avio_read(io, &byte, 1);
    const std::string returned = count == 1 ? std::string(1, static_cast<char>(byte)) : "";
    CAPTURE(input.httpCode());
    CAPTURE(returned);
    CAPTURE(input.lastError());
    CHECK(count < 0);
}
#endif
