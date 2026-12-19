#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <string>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "player/range_avio.hpp"

/// Play an Ether original through a cache. The origin names cut B, but a
/// proxy appends its stale ETag for cut A. The last header alone cannot
/// certify the bytes as the edition the viewer chose.
TEST_CASE("QA conflicting ETags cannot verify a different Ether cut") {
    constexpr int size = 3 * 1024 * 1024;
    httplib::Server server;
    server.Get("/movie", [](const auto& req, auto& res) {
        const bool changed = req.get_param_value("sig") == "rotated";
        if (changed) res.set_header("ETag", "\"cut-B\"");
        res.set_header("ETag", "\"cut-A\"");
        res.set_content(std::string(size, changed ? 'B' : 'A'), "video/x-matroska");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();

    using Reader = player::RangeAvio;
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/movie?sig=";
    Reader::GrantExpectations grant;
    grant.editionId = "original";
    grant.representationId = "cut-A";
    grant.byteLength = size;
    grant.strongEtag = "\"cut-A\"";
    grant.mediaUrl = url + "initial";
    std::string error;
    uint8_t byte = 0;
    {
        Reader control;
        REQUIRE_MESSAGE(control.open(grant.mediaUrl, error, Reader::RangePolicy::Strict, &grant),
                        error);
        REQUIRE(control.grantVerified());
        REQUIRE(avio_read(control.context(), &byte, 1) == 1);
        REQUIRE(byte == 'A');
    }
    grant.mediaUrl = url + "rotated";
    Reader reader;
    const bool opened = reader.open(grant.mediaUrl, error, Reader::RangePolicy::Strict, &grant);
    const int count = opened ? avio_read(reader.context(), &byte, 1) : 0;
    const std::string returned = count == 1 ? std::string(1, char(byte)) : "";
    CAPTURE(reader.httpCode());
    CAPTURE(reader.grantVerified());
    CAPTURE(returned);
    CAPTURE(error);
    CHECK_FALSE(reader.grantVerified());
    CHECK(count <= 0);
}
#endif
