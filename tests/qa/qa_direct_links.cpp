#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <chrono>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>

#include <httplib/httplib.h>
extern "C" {
#include <libavutil/intreadwrite.h>
}

#include "media/media_source.hpp"
#include "player/media_io_worker.hpp"
#include "player/playback_core.hpp"
#include "ui/add_source_screen.hpp"

namespace {
struct MovieServer {
    httplib::Server server;
    std::thread listener;
    std::string serve(std::string movie) {
        // This httplib version does not clamp a requested end beyond EOF.
        // Pad the small MP4 with a valid free box to fill one AVIO window.
        const auto end = movie.size();
        REQUIRE(end + 8 <= 2 * 1024 * 1024);
        movie.resize(2 * 1024 * 1024);
        AV_WB32(movie.data() + end, movie.size() - end);
        movie.replace(end + 4, 4, "free");
        server.Get("/Movie.mp4", [movie = std::move(movie)](const auto&, auto& response) {
            response.set_content(movie, "video/mp4");
        });
        const int port = server.bind_to_any_port("127.0.0.1");
        REQUIRE(port > 0);
        listener = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
        return "http://127.0.0.1:" + std::to_string(port) + "/Movie.mp4?sig=Qa123";
    }
    ~MovieServer() {
        server.stop();
        if (listener.joinable()) listener.join();
    }
};

std::string movieBytes() {
    std::ifstream file(SILO_FIXTURE_DIR "/spike-hdr10.mp4", std::ios::binary);
    REQUIRE(file.good());
    return std::string(std::istreambuf_iterator<char>{file}, {});
}

player::IoEvent openLink(const std::string& uri) {
    using namespace std::chrono;
    player::MediaIoWorker worker;
    const player::AttemptKey key{1, 1};
    REQUIRE(worker.open(key, uri));
    const auto deadline = steady_clock::now() + seconds(5);
    while (steady_clock::now() < deadline) {
        if (auto event = worker.pollControl()) {
            worker.close(key);
            REQUIRE(worker.waitClosed(key, seconds(2)));
            return *event;
        }
        std::this_thread::sleep_for(milliseconds(1));
    }
    FAIL("No open result from the media worker");
    return {};
}
} // namespace

/// The viewer saves a pasted link beginning with HTTP:// using Down and OK.
/// Only the scheme changes case. The path and signature must still work.
TEST_CASE("QA uppercase HTTP links saved by the remote open like lowercase links") {
    const auto movie = movieBytes();
    MovieServer host;
    auto uri = host.serve(movie);
    const auto control = openLink(uri);
    REQUIRE_MESSAGE(control.kind == player::IoEvent::Kind::Opened, control.error);
    uri.replace(0, 4, "HTTP");
    ui::AddSourceScreen screen(uri);
    for (int i = 0; i < 10 && screen.focusedId() != "add-source-save"; ++i)
        screen.handleKey(ui::RemoteKey::Down, {});
    REQUIRE(screen.focusedId() == "add-source-save");
    const auto result = screen.handleKey(ui::RemoteKey::Enter, {});
    REQUIRE(result.kind == ui::AddSourceScreen::Result::Kind::Submit);
    REQUIRE(result.uri.substr(4) == uri.substr(4));
    REQUIRE(media::SourceResolver::probe(result.uri).type == media::SourceType::Http);
    const auto event = openLink(result.uri);
    CAPTURE(event.error);
    CHECK(event.kind == player::IoEvent::Kind::Opened);
}

/// An original HDR10 MP4 has embedded poster art. The same movie should
/// remain playable with its original video, audio and colour information.
TEST_CASE("QA an MP4 cover image is not a second movie track") {
    auto movie = movieBytes();
    MovieServer controlHost;
    player::Demuxer original;
    std::string error;
    REQUIRE_MESSAGE(original.openUrl(controlHost.serve(movie), error), error);
    const auto control = player::planPlaybackRoute(original);
    REQUIRE_MESSAGE(control.playable(), control.error);

    // In this fixture moov/udta/meta/ilst all end at EOF, after mdat. Append
    // an iTunes covr/data item (type 14, one-pixel PNG) in memory only.
    static constexpr char cover[] =
        "\0\0\0\x5c" "covr" "\0\0\0\x54" "data" "\0\0\0\x0e\0\0\0\0"
        "\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\1\0\0\0\1\x08\x04\0\0\0"
        "\xb5\x1c\x0c\x02\0\0\0\x0bIDATx\xda" "cd\xf8\x0f\0\1\5\1\1"
        "'\x18\xe3\x66\0\0\0\0IEND\xae\x42\x60\x82";
    static_assert(sizeof(cover) - 1 == 92);
    for (const char* atom : {"moov", "udta", "meta", "ilst"}) {
        const auto pos = movie.rfind(atom);
        REQUIRE(pos != std::string::npos);
        REQUIRE(pos >= 4);
        auto* size = movie.data() + pos - 4;
        const auto oldSize = AV_RB32(size);
        REQUIRE(oldSize == movie.size() - (pos - 4));
        AV_WB32(size, oldSize + sizeof(cover) - 1);
    }
    movie.append(cover, sizeof(cover) - 1);
    MovieServer host;
    player::Demuxer decorated;
    REQUIRE_MESSAGE(decorated.openUrl(host.serve(movie), error), error);
    const auto plan = player::planPlaybackRoute(decorated);
    CAPTURE(original.streams().size());
    CAPTURE(decorated.streams().size());
    CAPTURE(decorated.streams().back().codecName);
    CAPTURE(plan.error);
    REQUIRE(plan.playable());
    CHECK(plan.videoStreamIndex == control.videoStreamIndex);
    CHECK(plan.audio.streamIndex == control.audio.streamIndex);
    CHECK(plan.hdr.colorTransfer == control.hdr.colorTransfer);
}
#endif
