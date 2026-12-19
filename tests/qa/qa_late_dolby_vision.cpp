#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <fstream>
#include <string>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavutil/intreadwrite.h>
}

#include "player/playback_core.hpp"

/// Paste a remux with a short HDR10 intro before the first Dolby Vision
/// RPU. The MP4 writer omitted dvvC. Do not treat the whole movie as
/// ordinary HEVC just because the opening picture had no dynamic metadata.
TEST_CASE("QA a short HDR intro cannot hide Dolby Vision from the playback route") {
    const auto path = SILO_FIXTURE_DIR "/dv-p81.mp4";
    std::string error;
    player::Demuxer original;
    REQUIRE_MESSAGE(original.open(path, error), error);
    REQUIRE(player::planPlaybackRoute(original).dolbyProfile == 8);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    REQUIRE(file.good());
    const auto size = static_cast<size_t>(file.tellg());
    // Give the trailing MP4 index a complete HTTP window.
    std::string movie(size + 2 * 1024 * 1024, '\0');
    file.seekg(0);
    REQUIRE(file.read(movie.data(), size).good());
    AV_WB32(movie.data() + size, movie.size() - size);
    movie.replace(size + 4, 4, "free");
    const auto config = movie.rfind("dvvC");
    REQUIRE(config != std::string::npos);
    REQUIRE(config > movie.rfind("moov"));
    movie.replace(config, 4, "free");

    // Replace only the first twelve RPU NALs with equal-length HEVC
    // filler data (type 38), keeping the MP4 sample offsets intact.
    constexpr int intro = 12;
    const std::string prefix("\x7c\x01\x19", 3);
    size_t cursor = movie.find("mdat");
    REQUIRE(cursor != std::string::npos);
    for (int i = 0; i < intro; ++i) {
        const auto pos = movie.find(prefix, cursor);
        REQUIRE(pos < config);
        const auto length = AV_RB32(movie.data() + pos - 4);
        REQUIRE(length == 203);
        movie.replace(pos, length, std::string("\x4c\x01", 2) +
                      std::string(length - 3, '\xff') + '\x80');
        cursor = pos + length;
    }
    const auto next = movie.find(prefix, cursor);
    REQUIRE(next < config);
    const auto rpu = movie.substr(next, AV_RB32(movie.data() + next - 4));
    httplib::Server server;
    server.Get("/film.mp4", [&](const auto&, auto& response) {
        response.set_header("ETag", "\"qa-intro\"");
        response.set_content_provider(movie.size(), "video/mp4",
            [&](size_t offset, size_t count, httplib::DataSink& sink) {
                return sink.write(movie.data() + offset, count);
            });
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    player::Demuxer remux;
    const auto link = "http://127.0.0.1:" + std::to_string(port) + "/film.mp4?sig=QA_ONLY";
    REQUIRE_MESSAGE(remux.openUrl(link, error), error);
    const auto plan = player::planPlaybackRoute(remux);
    if (!plan.playable()) {
        CHECK_FALSE(plan.error.empty());
        return;
    }
    player::Packet picture;
    for (int i = 0; i <= intro; ++i) {
        do {
            REQUIRE(remux.readNext(picture));
        } while (picture.kind != player::StreamKind::Video);
        REQUIRE(picture.data);
        if (i < intro) REQUIRE(picture.data->find(prefix) == std::string::npos);
    }
    REQUIRE(picture.data->find(rpu) != std::string::npos);
    CAPTURE(picture.ptsNs);
    CAPTURE(rpu.size());
    CAPTURE(plan.videoCodec);
    CAPTURE(plan.hdr.colorTransfer);
    CHECK(plan.dolbyProfile == 8);
}
#endif
