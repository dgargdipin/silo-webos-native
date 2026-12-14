#include <doctest.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <optional>
#include <string>
#include <thread>

#ifdef SILO_HAVE_LIBCURL
#include <httplib/httplib.h>
#endif

#include "player/media_io_worker.hpp"

namespace {
using namespace std::chrono_literals;
using player::IoEvent;
using player::StreamKind;
constexpr player::AttemptKey initial{1, 1};
constexpr int64_t second = 1'000'000'000;

template <typename Ready>
bool waitFor(Ready ready) {
    const auto until = std::chrono::steady_clock::now() + 3s;
    do {
        if (ready()) return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < until);
    return false;
}

player::IoSelection openMovie(player::MediaIoWorker& worker, const std::string& path) {
    REQUIRE(worker.open(initial, path));
    std::optional<IoEvent> event;
    REQUIRE(waitFor([&] { return (event = worker.pollControl()).has_value(); }));
    REQUIRE_MESSAGE(event->kind == IoEvent::Kind::Opened, event->error);
    REQUIRE(event->inventory);
    player::IoSelection tracks;
    for (const auto& stream : event->inventory->streams) {
        if (stream.kind == StreamKind::Video) tracks.video = stream.index;
        if (stream.kind == StreamKind::Audio && tracks.audio < 0) tracks.audio = stream.index;
        if (stream.kind == StreamKind::Subtitle) tracks.subtitle = stream.index;
    }
    REQUIRE(tracks.video >= 0);
    REQUIRE(tracks.audio >= 0);
    return tracks;
}

void consumeMedia(player::MediaIoWorker& worker) {
    while (worker.pollPacket(StreamKind::Video)) {}
    while (worker.pollPacket(StreamKind::Audio)) {}
}
} // namespace

/// Enable subtitles at the opening picture after the producer buffered a
/// few seconds. The line at two seconds is still in the viewer's future.
TEST_CASE("QA enabling subtitles during read-ahead keeps the first upcoming line") {
    const char* path = SILO_FIXTURE_DIR "/long-mixed.mkv";
    player::Demuxer reference;
    std::string error;
    REQUIRE_MESSAGE(reference.open(path, error), error);
    player::Packet first;
    while (reference.readNext(first) && first.kind != StreamKind::Subtitle) {}
    REQUIRE(first.kind == StreamKind::Subtitle);
    REQUIRE(first.hasPts);
    REQUIRE(first.ptsNs >= 2 * second);

    player::MediaIoWorker worker;
    auto tracks = openMovie(worker, path);
    REQUIRE(tracks.subtitle == first.streamIndex);
    tracks.subtitle = -1;
    REQUIRE(worker.prepare(initial, tracks));
    // At 15 fps plus 48 kHz AAC this fits in the default handoff. No
    // consumer has even taken the opening picture while the worker fills it.
    REQUIRE(waitFor([&] { return worker.stats().packetsPushed >= 220; }));
    const auto picture = worker.pollPacket(StreamKind::Video);
    REQUIRE(picture);
    REQUIRE(picture->packet.hasPts);
    REQUIRE(picture->packet.ptsNs < first.ptsNs);
    REQUIRE(worker.selectSubtitle(initial, first.streamIndex));
    std::optional<player::IoSubtitlePacket> cue;
    REQUIRE(waitFor([&] {
        consumeMedia(worker);
        cue = worker.pollSubtitlePacket();
        return cue.has_value() || worker.subtitleState().endOfInput;
    }));
    REQUIRE(cue);
    REQUIRE(cue->packet.hasPts);
    CAPTURE(picture->packet.ptsNs);
    CAPTURE(worker.subtitleState().dropped);
    CHECK(cue->packet.ptsNs == first.ptsNs);
}

#ifdef SILO_HAVE_LIBCURL
/// Skip to the credits while a CDN range request is stuck. Only that old
/// request returns 503. All requests made for the new chapter can succeed.
TEST_CASE("QA an obsolete HTTP failure cannot strand an admitted chapter seek") {
    std::ifstream file(SILO_FIXTURE_DIR "/chapter-fixture.mkv", std::ios::binary | std::ios::ate);
    REQUIRE(file.good());
    std::string movie(static_cast<size_t>(file.tellg()), '\0');
    file.seekg(0);
    REQUIRE(file.read(movie.data(), movie.size()));
    std::atomic<bool> delayNext{false}, blocked{false};
    std::promise<void> release;
    const auto resume = release.get_future().share();
    httplib::Server server;
    server.Get("/movie.mkv", [&](const auto&, auto& response) {
        if (delayNext.exchange(false)) {
            blocked = true;
            resume.wait_for(5s);
            response.status = 503;
            return;
        }
        response.set_content(movie, "video/x-matroska");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    player::MediaIoWorker worker;
    const auto url = "http://127.0.0.1:" + std::to_string(port) + "/movie.mkv";
    // Verify that this URL serves a seekable picture at the chapter before
    // introducing a failure on the old segment.
    player::Demuxer control;
    std::string error;
    REQUIRE_MESSAGE(control.openUrl(url, error), error);
    REQUIRE_MESSAGE(control.seekToNs(120 * second), control.error());
    player::Packet target;
    while (control.readNext(target) && target.kind != StreamKind::Video) {}
    REQUIRE(target.kind == StreamKind::Video);
    REQUIRE(target.hasPts);
    REQUIRE(target.ptsNs >= 115 * second);
    REQUIRE(target.ptsNs <= 125 * second);

    const auto tracks = openMovie(worker, url);
    REQUIRE(worker.prepare(initial, tracks));
    std::optional<player::IoPacket> opening;
    REQUIRE(waitFor([&] { return (opening = worker.pollPacket(StreamKind::Video)).has_value(); }));
    REQUIRE(opening->key == initial);
    delayNext = true;
    REQUIRE(waitFor([&] {
        consumeMedia(worker);
        return blocked.load();
    }));
    const player::AttemptKey jump{1, 2};
    const bool admitted = worker.seek(jump, 120 * second);
    release.set_value();
    REQUIRE(admitted);
    bool acknowledged = false;
    std::string failure;
    std::optional<player::IoPacket> video;
    const bool answered = waitFor([&] {
        while (auto event = worker.pollControl()) {
            if (event->key != jump) continue;
            if (event->kind == IoEvent::Kind::SeekCompleted) acknowledged = true;
            if (event->kind == IoEvent::Kind::Failed) failure = event->error;
        }
        if (!video) video = worker.pollPacket(StreamKind::Video);
        return !failure.empty() || (acknowledged && video.has_value());
    });
    CAPTURE(admitted);
    CAPTURE(target.ptsNs);
    CAPTURE(acknowledged);
    CAPTURE(failure);
    CAPTURE(video.has_value());
    CAPTURE(worker.stats().controlsDropped);
    REQUIRE(answered);
    REQUIRE(failure.empty());
    REQUIRE(video);
    REQUIRE(video->key == jump);
    REQUIRE(video->packet.hasPts);
    CHECK(video->packet.ptsNs >= 115 * second);
    CHECK(video->packet.ptsNs <= 125 * second);
}
#endif
