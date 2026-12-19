#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <chrono>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavutil/intreadwrite.h>
}

#include "player/media_io_worker.hpp"

/// Paste a signed HTTP link to an HDR10+ MP4. For every picture, compare
/// the original dynamic metadata NAL with what the media worker delivers
/// in Annex B framing. The clip must contain at least one tagged picture.
TEST_CASE("QA signed HTTP playback preserves HDR10+ on every tagged picture") {
    using namespace std::chrono;
    using player::StreamKind;
    const auto path = SILO_FIXTURE_DIR "/spike-hdr10plus.mp4";
    player::Demuxer original;
    std::string error;
    REQUIRE_MESSAGE(original.open(path, error), error);
    const auto* video = original.findStream(StreamKind::Video);
    REQUIRE(video);
    REQUIRE(video->codecName == "hevc");
    REQUIRE(video->extradata.size() >= 22);
    REQUIRE((video->extradata[21] & 3) == 3); // four-byte NAL lengths

    // Fill the opening HTTP range with a trailing MP4 free box so httplib
    // can serve the entire requested window without changing media bytes.
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    std::string movie(std::istreambuf_iterator<char>{file}, {});
    const auto end = movie.size();
    REQUIRE(end + 8 <= 2 * 1024 * 1024);
    movie.resize(2 * 1024 * 1024);
    AV_WB32(movie.data() + end, movie.size() - end);
    movie.replace(end + 4, 4, "free");
    httplib::Server server;
    server.Get("/film.mp4", [&](const auto& req, auto& response) {
        if (req.get_param_value("sig") != "QA_HTTP") {
            response.status = 403;
            return;
        }
        response.set_header("ETag", "\"qa-hdr\"");
        response.set_content(movie, "video/mp4");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    player::MediaIoWorker worker;
    const player::AttemptKey key{1, 1};
    REQUIRE(worker.open(key, "http://127.0.0.1:" + std::to_string(port) + "/film.mp4?sig=QA_HTTP"));
    const auto deadline = steady_clock::now() + 5s;
    std::optional<player::IoEvent> event;
    while (!(event = worker.pollControl()) && steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    REQUIRE(event);
    REQUIRE_MESSAGE(event->kind == player::IoEvent::Kind::Opened, event->error);
    REQUIRE(event->inventory);
    REQUIRE(event->inventory->identityStrength == media::IdentityStrength::Verified);
    REQUIRE(worker.prepare(key, {.video = video->index}));
    const std::string signature("\xB5\x00\x3C\x00\x01", 5);
    int tagged = 0;
    player::Packet raw;
    while (original.readNext(raw)) {
        if (raw.kind != StreamKind::Video) continue;
        REQUIRE(raw.data);
        std::optional<player::IoPacket> delivered;
        while (!(delivered = worker.pollPacket(StreamKind::Video)) && steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        REQUIRE(delivered);
        REQUIRE(delivered->packet.data);
        REQUIRE(delivered->packet.ptsNs == raw.ptsNs);
        for (size_t pos = 0; pos + 4 <= raw.size();) {
            const auto length = AV_RB32(raw.data->data() + pos);
            pos += 4;
            REQUIRE(length >= 2);
            REQUIRE(length <= raw.size() - pos);
            const auto nal = raw.data->substr(pos, length);
            pos += length;
            if (((nal[0] >> 1) & 63) != 39 || nal.find(signature) == std::string::npos) continue;
            ++tagged;
            CAPTURE(raw.ptsNs);
            CAPTURE(length);
            CHECK(delivered->packet.data->find(std::string("\x00\x00\x01", 3) + nal) != std::string::npos);
        }
    }
    REQUIRE(original.eof());
    CHECK(tagged > 0);
}
#endif
