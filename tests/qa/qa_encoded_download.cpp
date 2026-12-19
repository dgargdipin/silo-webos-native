#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <httplib/httplib.h>
#include <zlib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "player/range_avio.hpp"

namespace {
std::string gzipMovie(const std::string& movie) {
    z_stream stream{};
    // Stored blocks keep even highly compressible fixtures above one window.
    REQUIRE(deflateInit2(&stream, Z_NO_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                         Z_DEFAULT_STRATEGY) == Z_OK);
    std::string encoded(deflateBound(&stream, movie.size()), '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(movie.data()));
    stream.avail_in = movie.size();
    stream.next_out = reinterpret_cast<Bytef*>(encoded.data());
    stream.avail_out = encoded.size();
    const int result = deflate(&stream, Z_FINISH);
    encoded.resize(stream.total_out);
    deflateEnd(&stream);
    REQUIRE(result == Z_STREAM_END);
    return encoded;
}
} // namespace

/// A download proxy serves the same MKV as identity or gzip. A pasted
/// link must not expose compressed wire bytes as original movie offsets.
TEST_CASE("QA a gzip cache cannot pass compressed ranges to the MKV demuxer") {
    std::ifstream file(SILO_FIXTURE_DIR "/long-mixed.mkv", std::ios::binary);
    REQUIRE(file.good());
    const std::string movie(std::istreambuf_iterator<char>{file}, {});
    const auto encoded = gzipMovie(movie);
    REQUIRE(encoded.size() > 2 * 1024 * 1024);
    httplib::Server server;
    server.Get("/film.mkv", [&](const auto& request, auto& reply) {
        const bool gzip = request.get_param_value("edge") == "gzip";
        if (gzip) reply.set_header("Content-Encoding", "gzip");
        reply.set_header("ETag", gzip ? "\"compressed\"" : "\"original\"");
        reply.set_content(gzip ? encoded : movie, "video/x-matroska");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/film.mkv?edge=";
    for (const std::string edge : {"plain", "gzip"}) {
        player::RangeAvio input;
        std::string error;
        if (!input.open(url + edge, error)) {
            REQUIRE_MESSAGE(edge == "gzip", error);
            CHECK_FALSE(error.empty());
            continue;
        }
        uint8_t bytes[4]{};
        const int count = avio_read(input.context(), bytes, sizeof(bytes));
        CAPTURE(edge);
        CAPTURE(input.httpCode());
        CAPTURE(input.lastError());
        CAPTURE(input.size());
        if (edge == "gzip" && count < 0) continue;
        REQUIRE(count == 4);
        const std::string header(reinterpret_cast<const char*>(bytes), sizeof(bytes));
        const bool gzipHeader = header == encoded.substr(0, 4);
        const bool ebmlHeader = header == movie.substr(0, 4);
        CAPTURE(gzipHeader);
        if (edge == "plain") REQUIRE(ebmlHeader);
        else CHECK(ebmlHeader);
    }
}
#endif
