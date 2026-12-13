#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(SILO_HAVE_LIBCURL)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "player/demuxer.hpp"
#include "player/media_io_worker.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

using namespace std::chrono_literals;

namespace {

player::AttemptKey makeKey(uint64_t session, uint64_t segment, uint64_t trackRevision = 0) {
    player::AttemptKey key;
    key.session = session;
    key.segment = segment;
    key.trackRevision = trackRevision;
    return key;
}

std::string fixture(const std::string& name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/" + name;
        if (std::filesystem::exists(candidate)) return candidate;
    }
    return {};
}

// Bounded poll: the worker publishes asynchronously, so a test waits with a
// deadline instead of guessing a sleep length.
bool waitFor(const std::function<bool()>& done, std::chrono::milliseconds timeout = 10000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (done()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
}

// Waits until `counter` stops growing (the producer is blocked on the handoff
// bound) and returns the value it stopped at.
uint64_t waitSettled(const std::function<uint64_t()>& counter,
                     std::chrono::milliseconds quiet = 50ms,
                     std::chrono::milliseconds timeout = 10000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    uint64_t value = counter();
    auto changedAt = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < deadline) {
        const uint64_t now = counter();
        if (now != value) {
            value = now;
            changedAt = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - changedAt >= quiet) {
            return value;
        }
        std::this_thread::sleep_for(1ms);
    }
    return value;
}

struct Drained {
    std::vector<player::IoPacket> packets;
    std::vector<player::IoEvent> events;
};

// Drains packets and control evidence until `terminal` arrives (or another
// terminal event ends the attempt, or the deadline expires).
bool drainUntil(player::MediaIoWorker& worker, player::IoEvent::Kind terminal, Drained& out,
                std::chrono::milliseconds timeout = 10000ms) {
    return waitFor(
        [&] {
            while (auto packet = worker.pollPacket(player::StreamKind::Video))
                out.packets.push_back(std::move(*packet));
            while (auto packet = worker.pollPacket(player::StreamKind::Audio))
                out.packets.push_back(std::move(*packet));
            while (auto event = worker.pollControl()) {
                const bool match = event->kind == terminal;
                out.events.push_back(std::move(*event));
                if (match) return true;
                const player::IoEvent::Kind kind = out.events.back().kind;
                if (kind == player::IoEvent::Kind::Failed ||
                    kind == player::IoEvent::Kind::Cancelled)
                    return true; // the attempt ended: `terminal` can no longer arrive
            }
            return false;
        },
        timeout);
}

std::optional<player::IoEvent> waitEvent(player::MediaIoWorker& worker,
                                         player::IoEvent::Kind kind, Drained& out,
                                         std::chrono::milliseconds timeout = 10000ms) {
    drainUntil(worker, kind, out, timeout);
    for (const player::IoEvent& event : out.events)
        if (event.kind == kind) return event;
    return std::nullopt;
}

std::optional<player::IoEvent> waitControl(player::MediaIoWorker& worker,
                                           player::IoEvent::Kind kind, Drained& out,
                                           std::chrono::milliseconds timeout = 10000ms) {
    // Control-only wait for the tests that must not drain packets: a full
    // packet lane is what keeps the producer blocked there.
    std::optional<player::IoEvent> found;
    waitFor(
        [&] {
            while (auto event = worker.pollControl()) {
                const bool match = event->kind == kind;
                out.events.push_back(std::move(*event));
                if (match) {
                    found = out.events.back();
                    return true;
                }
                const player::IoEvent::Kind seen = out.events.back().kind;
                if (seen == player::IoEvent::Kind::Failed || seen == player::IoEvent::Kind::Cancelled)
                    return true;
            }
            return false;
        },
        timeout);
    return found;
}

bool reachedKind(const Drained& drained, player::IoEvent::Kind kind) {
    return std::any_of(drained.events.begin(), drained.events.end(),
                       [&](const player::IoEvent& event) { return event.kind == kind; });
}

bool hasStartCode(const std::string& data) {
    return (data.size() >= 4 && data.compare(0, 4, std::string("\x00\x00\x00\x01", 4)) == 0) ||
           (data.size() >= 3 && data.compare(0, 3, std::string("\x00\x00\x01", 3)) == 0);
}

int firstStreamOf(const player::OpenedMedia& media, player::StreamKind kind) {
    for (const player::StreamInfo& info : media.streams)
        if (info.kind == kind) return info.index;
    return -1;
}

// Inventory of the fixture, published before any packet by open().
struct Opened {
    player::IoEvent event;
    int video = -1;
    int audio = -1;
    int subtitle = -1;
};

std::optional<Opened> openFixture(player::MediaIoWorker& worker, const player::AttemptKey& key,
                                  const std::string& path, Drained& drained) {
    if (!worker.open(key, path)) return std::nullopt;
    auto event = waitEvent(worker, player::IoEvent::Kind::Opened, drained);
    if (!event || !event->inventory) return std::nullopt;
    Opened out;
    out.video = firstStreamOf(*event->inventory, player::StreamKind::Video);
    out.audio = firstStreamOf(*event->inventory, player::StreamKind::Audio);
    out.subtitle = firstStreamOf(*event->inventory, player::StreamKind::Subtitle);
    out.event = std::move(*event);
    return out;
}

bool accountingBalances(const player::MediaIoWorker::Stats& stats) {
    return stats.packetsRead == stats.packetsPushed + stats.packetsFiltered +
                                     stats.packetsRefused + stats.packetsFailed;
}

#if defined(SILO_HAVE_LIBCURL)
// A loopback HTTP server that answers ranged requests but withholds its first
// response until release(): the audit's stalled-open fixture, so an attempt can
// be in flight while another attempt replaces it.
class StallServer {
public:
    explicit StallServer(std::vector<uint8_t> bytes) : data_(std::move(bytes)) {}
    ~StallServer() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
            stopping_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
        if (fd_ >= 0) ::close(fd_);
    }

    bool start() {
        if (data_.empty()) return false;
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(fd_, (sockaddr*)&addr, sizeof(addr)) < 0 || ::listen(fd_, 8) < 0) return false;
        socklen_t len = sizeof(addr);
        ::getsockname(fd_, (sockaddr*)&addr, &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
        return true;
    }

    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/stalled.mkv";
    }

    bool waitForRequest(std::chrono::milliseconds timeout = 10000ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return wake_.wait_for(lock, timeout, [&] { return requests_ > 0; });
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
        }
        wake_.notify_all();
    }

private:
    void serve() {
        for (;;) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(fd_, &readable);
            timeval tv{0, 100000};
            if (::select(fd_ + 1, &readable, nullptr, nullptr, &tv) <= 0) {
                if (stopping_) return;
                continue;
            }
            const int client = ::accept(fd_, nullptr, nullptr);
            if (client < 0) continue;
            respond(client);
            ::close(client);
        }
    }

    void respond(int client) {
        std::string request;
        char buffer[2048];
        while (request.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) return;
            request.append(buffer, (size_t)n);
        }
        int64_t begin = 0, end = static_cast<int64_t>(data_.size()) - 1;
        if (const auto at = request.find("bytes="); at != std::string::npos)
            std::sscanf(request.c_str() + at + 6, "%lld-%lld", (long long*)&begin, (long long*)&end);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ++requests_;
            wake_.notify_all();
            // Hold the response so the caller's open stays in flight.
            wake_.wait_for(lock, 30s, [&] { return released_; });
        }
        if (begin < 0) begin = 0;
        if (end >= static_cast<int64_t>(data_.size()))
            end = static_cast<int64_t>(data_.size()) - 1;
        if (end < begin) return;
        const std::string head =
            "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
            std::to_string(end - begin + 1) + "\r\nContent-Range: bytes " + std::to_string(begin) +
            "-" + std::to_string(end) + "/" + std::to_string(data_.size()) +
            "\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n";
        sendAll(client, head);
        sendAll(client, std::string((const char*)data_.data() + begin, (size_t)(end - begin + 1)));
    }

    static void sendAll(int client, const std::string& bytes) {
        size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t n =
                ::send(client, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
            if (n <= 0) return;
            offset += (size_t)n;
        }
    }

    std::vector<uint8_t> data_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool released_ = false;
    bool stopping_ = false;
    int requests_ = 0;
    int fd_ = -1;
    uint16_t port_ = 0;
    std::thread thread_;
};

std::vector<uint8_t> fixtureBytes(const std::string& name) {
    const std::string path = fixture(name);
    if (path.empty()) return {};
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}
#endif

} // namespace

TEST_CASE("m3 media worker open publishes the probe inventory") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(1, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    CHECK(opened->event.key == key);

    const player::OpenedMedia& media = *opened->event.inventory;
    CHECK(media.durationNs > 0);
    int videoCount = 0, audioCount = 0, subtitleCount = 0;
    std::string videoCodec;
    for (const player::StreamInfo& info : media.streams) {
        if (info.kind == player::StreamKind::Video) {
            ++videoCount;
            videoCodec = info.codecName;
        } else if (info.kind == player::StreamKind::Audio) {
            ++audioCount;
        } else if (info.kind == player::StreamKind::Subtitle) {
            ++subtitleCount;
        }
    }
    CHECK(videoCount == 1);
    CHECK(videoCodec == "h264");
    CHECK(audioCount >= 2);
    CHECK(subtitleCount >= 1);

    // Opening is inventory, not playback: nothing is read before prepare().
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Audio).has_value());
    CHECK_FALSE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker pushes only the selected streams in decode order") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(2, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    REQUIRE(opened->audio >= 0);

    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    REQUIRE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));

    int video = 0, audio = 0, filteredOut = 0;
    bool selectedOnly = true, ordered = true, payloadStable = true, annexB = true;
    int64_t lastVideoDts = 0, lastAudioDts = 0;
    bool haveVideoDts = false, haveAudioDts = false;
    uint64_t lastVideoSeq = 0, lastAudioSeq = 0;
    bool seqOrdered = true;
    for (const player::IoPacket& packet : drained.packets) {
        if (packet.key != key) selectedOnly = false;
        if (!packet.packet.data || packet.packet.data->empty()) payloadStable = false;
        if (packet.packet.kind == player::StreamKind::Video) {
            ++video;
            // Decode order per stream: the handoff lanes are drained
            // independently, so only a stream's own sequence is monotonic.
            if (packet.packet.seq <= lastVideoSeq) seqOrdered = false;
            lastVideoSeq = packet.packet.seq;
            if (packet.packet.streamIndex != opened->video) selectedOnly = false;
            if (packet.packet.hasDts) {
                if (haveVideoDts && packet.packet.dtsNs < lastVideoDts) ordered = false;
                lastVideoDts = packet.packet.dtsNs;
                haveVideoDts = true;
            }
            // Video is converted to Annex-B on the worker thread.
            if (!hasStartCode(*packet.packet.data)) annexB = false;
        } else if (packet.packet.kind == player::StreamKind::Audio) {
            ++audio;
            if (packet.packet.seq <= lastAudioSeq) seqOrdered = false;
            lastAudioSeq = packet.packet.seq;
            if (packet.packet.streamIndex != opened->audio) selectedOnly = false;
            if (packet.packet.hasDts) {
                if (haveAudioDts && packet.packet.dtsNs < lastAudioDts) ordered = false;
                lastAudioDts = packet.packet.dtsNs;
                haveAudioDts = true;
            }
        } else {
            filteredOut++;
        }
    }
    CHECK(selectedOnly);
    CHECK(seqOrdered);
    CHECK(payloadStable);
    CHECK(ordered);
    CHECK(annexB);
    CHECK(video > 0);
    CHECK(audio > 0);
    CHECK(filteredOut == 0); // nothing but selected video/audio crosses the handoff

    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsPushed == drained.packets.size());
    CHECK(stats.packetsConverted == static_cast<uint64_t>(video));
    CHECK(stats.packetsRefused == 0);
    CHECK(stats.packetsFailed == 0);
    CHECK(stats.packetsFiltered > 0); // the second audio track and the subtitle track
    CHECK(accountingBalances(stats));
    CHECK(stats.bytesPushed > 0);

    // The watermark is the last packet the producer pushed, and EOF comes
    // after every one of them.
    const uint64_t lastSeq = std::max(lastVideoSeq, lastAudioSeq);
    for (const player::IoEvent& event : drained.events) {
        if (event.kind != player::IoEvent::Kind::EndOfInput) continue;
        CHECK(event.key == key);
        CHECK(event.lastSequence == lastSeq);
    }
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker hands off the demuxed payloads unchanged") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(3, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    REQUIRE(opened->audio >= 0);

    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    REQUIRE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));

    // Reference: the same file read by a plain demuxer. Audio is not converted,
    // so its bytes must be identical; video carries the same timestamps/flags
    // and only Annex-B framing is added on top of the demuxed bytes. The
    // handoff lanes are drained independently, so the comparison is per stream.
    player::Demuxer reference;
    std::string error;
    REQUIRE(reference.open(path, error));
    std::vector<player::Packet> referenceVideo;
    std::vector<player::Packet> referenceAudio;
    player::Packet packet;
    while (reference.readNext(packet)) {
        if (packet.streamIndex == opened->video) referenceVideo.push_back(packet);
        if (packet.streamIndex == opened->audio) referenceAudio.push_back(packet);
    }
    CHECK(reference.eof());

    std::vector<player::IoPacket> videoPackets;
    std::vector<player::IoPacket> audioPackets;
    for (const player::IoPacket& handed : drained.packets) {
        CHECK(handed.key == key);
        if (handed.packet.streamIndex == opened->video) videoPackets.push_back(handed);
        if (handed.packet.streamIndex == opened->audio) audioPackets.push_back(handed);
    }
    REQUIRE(referenceVideo.size() == videoPackets.size());
    REQUIRE(referenceAudio.size() == audioPackets.size());
    REQUIRE_FALSE(videoPackets.empty());
    REQUIRE_FALSE(audioPackets.empty());

    bool identity = true;
    for (size_t i = 0; i < videoPackets.size(); ++i) {
        const player::Packet& expected = referenceVideo[i];
        const player::Packet& actual = videoPackets[i].packet;
        if (actual.kind != expected.kind || actual.streamIndex != expected.streamIndex) identity = false;
        if (actual.ptsNs != expected.ptsNs || actual.dtsNs != expected.dtsNs) identity = false;
        if (actual.hasPts != expected.hasPts || actual.hasDts != expected.hasDts) identity = false;
        if (actual.keyFrame != expected.keyFrame) identity = false;
        if (!actual.data || !expected.data) {
            identity = false;
            continue;
        }
        if (actual.size() < expected.size()) identity = false; // Annex-B never shrinks
        if (!hasStartCode(*actual.data)) identity = false;
    }
    for (size_t i = 0; i < audioPackets.size(); ++i) {
        const player::Packet& expected = referenceAudio[i];
        const player::Packet& actual = audioPackets[i].packet;
        if (actual.kind != expected.kind || actual.streamIndex != expected.streamIndex) identity = false;
        if (actual.ptsNs != expected.ptsNs || actual.dtsNs != expected.dtsNs) identity = false;
        if (actual.hasPts != expected.hasPts || actual.hasDts != expected.hasDts) identity = false;
        if (actual.keyFrame != expected.keyFrame) identity = false;
        if (!actual.data || !expected.data) {
            identity = false;
            continue;
        }
        if (*actual.data != *expected.data) identity = false;
    }
    CHECK(identity);
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker publishes eof only after the last pushed packet") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 2; // a bounded window keeps packets in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(4, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitControl(worker, player::IoEvent::Kind::Prepared, drained).has_value());

    // The producer stops at the handoff bound while the source still has
    // media, and nothing is drained from here: no terminal evidence may appear.
    const uint64_t pushedWhileBlocked = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedWhileBlocked > 0);
    CHECK(pushedWhileBlocked <= 2 * config.limits.maxPackets);
    int prematureTerminals = 0;
    waitFor(
        [&] {
            while (auto event = worker.pollControl()) {
                if (event->kind == player::IoEvent::Kind::EndOfInput ||
                    event->kind == player::IoEvent::Kind::Failed)
                    ++prematureTerminals;
                drained.events.push_back(std::move(*event));
            }
            return false; // poll for the whole window
        },
        100ms);
    CHECK(prematureTerminals == 0);

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));
    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsPushed > pushedWhileBlocked);
    uint64_t lastSeq = 0;
    for (const player::IoPacket& packet : drained.packets)
        if (packet.packet.seq > lastSeq) lastSeq = packet.packet.seq;
    for (const player::IoEvent& event : drained.events)
        if (event.kind == player::IoEvent::Kind::EndOfInput)
            CHECK(event.lastSequence == lastSeq);
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker cancel wakes a blocked producer and reports cancelled") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 1; // one packet per lane, then the producer blocks
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(5, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    // Nothing is consumed from here on: the producer reaches the lane bound
    // and blocks inside pushPacket.
    const uint64_t pushedWhileBlocked = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedWhileBlocked > 0);
    CHECK(pushedWhileBlocked <= 2 * config.limits.maxPackets);

    const auto start = std::chrono::steady_clock::now();
    worker.cancel(key);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK_MESSAGE(elapsed < 250ms,
                  "cancel took " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                                 << " ms");

    // Cancelled, never Completed: no EndOfInput and no Failed for this attempt.
    Drained after;
    const bool terminated = drainUntil(worker, player::IoEvent::Kind::Cancelled, after, 10000ms);
    REQUIRE(terminated);
    CHECK(reachedKind(after, player::IoEvent::Kind::Cancelled));
    CHECK_FALSE(reachedKind(after, player::IoEvent::Kind::EndOfInput));
    CHECK_FALSE(reachedKind(after, player::IoEvent::Kind::Failed));
    bool reasonPresent = false;
    for (const player::IoEvent& event : after.events)
        if (event.kind == player::IoEvent::Kind::Cancelled) {
            CHECK(event.key == key);
            reasonPresent = !event.error.empty();
        }
    CHECK(reasonPresent);
    // A cancelled attempt accepts no further work.
    CHECK_FALSE(worker.prepare(key, selection));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker drops a superseded attempt on both boundaries") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 4; // the first attempt owns media in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey first = makeKey(6, 1);
    Drained drained;
    const auto opened = openFixture(worker, first, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(first, selection));
    // Nothing is consumed: the first attempt reaches its lane bound with media
    // still in flight when the second attempt replaces it.
    const uint64_t pushedBefore = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedBefore > 0);
    CHECK(pushedBefore <= 2 * config.limits.maxPackets);

    // A second attempt replaces the first before any of its packets are
    // consumed, so the lanes still hold media that must never be delivered
    // as the new attempt's.
    const player::AttemptKey second = makeKey(7, 1);
    REQUIRE(worker.open(second, path));
    CHECK_FALSE(worker.prepare(first, selection)); // stale session: refused at admission
    Drained next;
    const auto reopened = waitEvent(worker, player::IoEvent::Kind::Opened, next);
    REQUIRE(reopened.has_value());
    CHECK(reopened->key == second);
    for (const player::IoEvent& event : next.events) CHECK(event.key == second);

    REQUIRE(worker.prepare(second, selection));
    Drained rest;
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, rest));
    int firstDelivered = 0;
    for (const player::IoPacket& packet : rest.packets)
        if (packet.key != second) ++firstDelivered;
    for (const player::IoEvent& event : rest.events)
        if (event.key != second) ++firstDelivered;
    CHECK(firstDelivered == 0);
    CHECK_FALSE(reachedKind(rest, player::IoEvent::Kind::Failed));
    CHECK_FALSE(reachedKind(rest, player::IoEvent::Kind::Cancelled));
    CHECK(rest.packets.size() > 0);
    worker.close(second);
    CHECK(worker.waitClosed(second, 10000ms));
}

TEST_CASE("m3 media worker admits a seek only with a new segment") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(20, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->video >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    // Consume the first segment completely, so everything that follows belongs
    // to the seek and nothing else.
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, drained));

    // A seek repeats nothing: the attempt's current key describes no new
    // segment, and an older segment or another session is not this attempt.
    CHECK_FALSE(worker.seek(key, 0));
    CHECK_FALSE(worker.seek(makeKey(20, 0), 0));
    CHECK_FALSE(worker.seek(makeKey(21, 2), 0));

    // The seek that carries the new segment is admitted, and its completion
    // carries that identity.
    const player::AttemptKey next = makeKey(20, 2);
    const int64_t target = opened->event.inventory->durationNs / 2;
    REQUIRE(worker.seek(next, target));
    Drained after;
    const auto completed = waitControl(worker, player::IoEvent::Kind::SeekCompleted, after);
    REQUIRE(completed.has_value());
    CHECK(completed->key == next);

    // Every packet and event produced after the seek carries it.
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, after));
    int stalePackets = 0, staleEvents = 0;
    for (const player::IoPacket& packet : after.packets)
        if (packet.key != next) ++stalePackets;
    for (const player::IoEvent& event : after.events)
        if (event.key != next) ++staleEvents;
    CHECK(stalePackets == 0);
    CHECK(staleEvents == 0);
    CHECK(after.packets.size() > 0);
    CHECK(accountingBalances(worker.stats()));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker drops the segment before a seek") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 4; // the previous segment owns media in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(21, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    const uint64_t pushedBefore = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedBefore > 0);
    CHECK(pushedBefore <= 2 * config.limits.maxPackets);

    // The seek arrives with the previous segment's media still queued: that
    // media belongs to the segment the viewer left and is never delivered.
    const player::AttemptKey next = makeKey(21, 2);
    REQUIRE(worker.seek(next, opened->event.inventory->durationNs / 2));
    Drained after;
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, after));
    int stale = 0;
    for (const player::IoPacket& packet : after.packets)
        if (packet.key != next) ++stale;
    for (const player::IoEvent& event : after.events)
        if (event.key != next) ++stale;
    CHECK(stale == 0);
    CHECK(reachedKind(after, player::IoEvent::Kind::SeekCompleted));
    CHECK(after.packets.size() > 0);
    CHECK(worker.stats().packetsPushed >= pushedBefore);
    CHECK(accountingBalances(worker.stats()));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker completes a seek while the packet lane stays full") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 1; // one packet per lane, then the producer blocks
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(22, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    const uint64_t pushedWhileBlocked = waitSettled([&] { return worker.stats().packetsPushed; });
    REQUIRE(pushedWhileBlocked > 0);
    CHECK(pushedWhileBlocked <= 2 * config.limits.maxPackets);

    // The audit's deadlock probe: the producer is parked inside pushPacket, so
    // the seek completion can only arrive if the identity advance wakes it. No
    // media is consumed here, so the lane stays full.
    const player::AttemptKey next = makeKey(22, 2);
    REQUIRE(worker.seek(next, opened->event.inventory->durationNs / 2));
    const auto completed = waitControl(worker, player::IoEvent::Kind::SeekCompleted, drained, 5000ms);
    REQUIRE_MESSAGE(completed.has_value(), "seek was admitted but never completed");
    CHECK(completed->key == next);
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker publishes a selection and keeps the selected subtitle") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxPackets = 2; // the previous revision owns media in flight
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(23, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->subtitle >= 0);
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitControl(worker, player::IoEvent::Kind::Prepared, drained).has_value());
    // The producer reaches the lane bound with the old revision's media queued;
    // none of it is consumed here, so a delivered stale packet would be visible.
    REQUIRE(waitSettled([&] { return worker.stats().packetsPushed; }) > 0);

    // A selection carries the new track revision; repeating the current one
    // describes no change and is refused.
    player::IoSelection withSubtitle = selection;
    withSubtitle.subtitle = opened->subtitle;
    CHECK_FALSE(worker.select(key, withSubtitle));
    const player::AttemptKey next = makeKey(23, 1, 1);
    REQUIRE(worker.select(next, withSubtitle));

    Drained after;
    const auto completed = waitControl(worker, player::IoEvent::Kind::SelectCompleted, after);
    REQUIRE(completed.has_value());
    CHECK(completed->key == next);
    // The selected subtitle is positive evidence, not a validation that is then
    // silently filtered: subtitle cues are produced where they are rendered.
    CHECK(completed->selection.subtitle == opened->subtitle);
    CHECK(completed->selection.video == opened->video);

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, after));
    int stale = 0;
    bool subtitlePacket = false;
    for (const player::IoPacket& packet : after.packets) {
        if (packet.key != next) ++stale;
        if (packet.packet.kind == player::StreamKind::Subtitle) subtitlePacket = true;
    }
    for (const player::IoEvent& event : after.events)
        if (event.key != next) ++stale;
    CHECK(stale == 0);
    CHECK_FALSE(subtitlePacket);
    CHECK(after.packets.size() > 0);
    CHECK(worker.stats().packetsFiltered > 0); // the subtitle stream is counted, not lost
    CHECK(accountingBalances(worker.stats()));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

TEST_CASE("m3 media worker acknowledges a close after the superseding attempt opened") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey first = makeKey(24, 1);
    const player::AttemptKey second = makeKey(25, 1);

#if defined(SILO_HAVE_LIBCURL)
    // The audit's probe: attempt A stalls in its initial HTTP transfer, close A
    // is requested, B opens, and A's reclamation must still be acknowledged.
    StallServer server(fixtureBytes("spike-clear.mkv"));
    REQUIRE(server.start());
    REQUIRE(worker.open(first, server.url()));
    REQUIRE(server.waitForRequest());
#else
    REQUIRE(worker.open(first, path));
    Drained opened;
    REQUIRE(waitEvent(worker, player::IoEvent::Kind::Opened, opened).has_value());
#endif

    worker.close(first);
    Drained drained;
    REQUIRE(worker.open(second, path));
    const auto reopened = waitEvent(worker, player::IoEvent::Kind::Opened, drained);
    REQUIRE(reopened.has_value());
    CHECK(reopened->key == second);

    // Reclamation belongs to the attempt that owns the resources: the close of
    // the superseded attempt is acknowledged for that attempt, not lost. Its
    // Closed event is refused by the handoff (that attempt is no longer the
    // consumer's), so the acknowledgement is the evidence that matters.
    CHECK(worker.waitClosed(first, 10000ms));
    CHECK(worker.closed(first));
    CHECK_FALSE(worker.closed(second));
    // Nothing of A is retrievable after its close was acknowledged.
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Audio).has_value());
#if defined(SILO_HAVE_LIBCURL)
    server.release();
#endif
    // B is unaffected: it is still the current attempt and can be closed.
    worker.close(second);
    CHECK(worker.waitClosed(second, 10000ms));
}

TEST_CASE("m3 media worker retrieves no packet after close") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(26, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitFor([&] { return worker.stats().packetsPushed >= 1; }));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
    // Queued delivery is invalidated with the close: nothing is retrievable.
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Audio).has_value());
    // Reclamation is published as evidence, and only once.
    Drained closed;
    REQUIRE(waitControl(worker, player::IoEvent::Kind::Closed, closed).has_value());
    int closings = 0;
    for (const player::IoEvent& event : closed.events)
        if (event.kind == player::IoEvent::Kind::Closed) ++closings;
    CHECK(closings == 1);
}

TEST_CASE("m3 media worker settles a cancel after a failed open") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey failed = makeKey(27, 1);
    REQUIRE(worker.open(failed, path + ".missing"));
    Drained drained;
    REQUIRE(waitEvent(worker, player::IoEvent::Kind::Failed, drained).has_value());

    // Cancellation of an already failed attempt settles once: Failed is the
    // attempt's terminal evidence, and no wait predicate stays true (a
    // continuously true predicate spins a core for the process's lifetime).
    const auto start = std::chrono::steady_clock::now();
    worker.cancel(failed);
    CHECK_FALSE(reachedKind(drained, player::IoEvent::Kind::Cancelled));
    worker.close(failed);
    CHECK(worker.waitClosed(failed, 5000ms));

    // Liveness: the worker is reusable immediately, so the bounded work below
    // completes well inside the wall clock instead of waiting on a busy thread.
    const player::AttemptKey next = makeKey(28, 1);
    Drained reopened;
    const auto opened = openFixture(worker, next, path, reopened);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(next, selection));
    REQUIRE(drainUntil(worker, player::IoEvent::Kind::EndOfInput, reopened));
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK_MESSAGE(elapsed < 10000ms,
                  "cancelled failed attempt blocked the worker for "
                      << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms");
    // No cancellation evidence was invented for the failed attempt.
    CHECK_FALSE(reachedKind(reopened, player::IoEvent::Kind::Cancelled));
}

TEST_CASE("m3 media worker accounts a conversion failure") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.failConversion = true; // a well-formed fixture cannot fail conversion on demand
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(29, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::Failed, drained));
    REQUIRE(reachedKind(drained, player::IoEvent::Kind::Failed));
    bool reasonPresent = false;
    for (const player::IoEvent& event : drained.events)
        if (event.kind == player::IoEvent::Kind::Failed) {
            CHECK(event.key == key);
            reasonPresent = event.error.find("conversion") != std::string::npos;
        }
    CHECK(reasonPresent);
    // Never a pass-through: no video packet was handed off as if converted.
    bool noVideo = true;
    for (const player::IoPacket& packet : drained.packets)
        if (packet.packet.kind == player::StreamKind::Video) noVideo = false;
    CHECK(noVideo);
    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsConverted == 0);
    // The packet that failed conversion was read and is accounted for.
    CHECK(stats.packetsFailed == 1);
    CHECK(accountingBalances(stats));
    CHECK_FALSE(reachedKind(drained, player::IoEvent::Kind::EndOfInput));
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker accounts an oversized packet instead of hanging") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker::Config config;
    config.limits.maxBytes = 512; // smaller than any video packet of the fixture
    player::MediaIoWorker worker(config);
    const player::AttemptKey key = makeKey(30, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));

    REQUIRE(drainUntil(worker, player::IoEvent::Kind::Failed, drained));
    bool budgetReason = false;
    for (const player::IoEvent& event : drained.events)
        if (event.kind == player::IoEvent::Kind::Failed)
            budgetReason = event.error.find("byte budget") != std::string::npos;
    CHECK(budgetReason);
    const player::MediaIoWorker::Stats stats = worker.stats();
    CHECK(stats.packetsFailed == 1);
    CHECK(accountingBalances(stats));
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker reports an unopenable resource as failed") {
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(31, 1);
    const std::string missing = fixture("spike-clear.mkv") + ".missing";
    REQUIRE(worker.open(key, missing));
    Drained drained;
    const auto failed = waitEvent(worker, player::IoEvent::Kind::Failed, drained);
    REQUIRE(failed.has_value());
    CHECK(failed->key == key);
    CHECK_FALSE(failed->error.empty());
    // A resource name can carry credentials: the evidence names the failure,
    // never the resource.
    CHECK(failed->error.find(".missing") == std::string::npos);
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker refuses a selection whose stream kind is wrong") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(32, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    REQUIRE(opened->audio >= 0);
    player::IoSelection selection;
    selection.video = opened->audio; // an audio stream is not the video track
    REQUIRE(worker.prepare(key, selection));
    const auto failed = waitEvent(worker, player::IoEvent::Kind::Failed, drained);
    REQUIRE(failed.has_value());
    CHECK(failed->error.find("not a video stream") != std::string::npos);
    CHECK_FALSE(worker.pollPacket(player::StreamKind::Video).has_value());
    CHECK(worker.stats().packetsPushed == 0);
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
}

TEST_CASE("m3 media worker acknowledges close exactly once") {
    const std::string path = fixture("spike-clear.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    const player::AttemptKey key = makeKey(33, 1);
    Drained drained;
    const auto opened = openFixture(worker, key, path, drained);
    REQUIRE(opened.has_value());
    player::IoSelection selection;
    selection.video = opened->video;
    selection.audio = opened->audio;
    REQUIRE(worker.prepare(key, selection));
    REQUIRE(waitFor([&] { return worker.stats().packetsPushed >= 1; }));

    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));
    CHECK(worker.closed(key));
    // Idempotent: a second close neither hangs nor produces a second Closed.
    worker.close(key);
    CHECK(worker.waitClosed(key, 10000ms));

    Drained closed;
    REQUIRE(waitEvent(worker, player::IoEvent::Kind::Closed, closed).has_value());
    int closedEvents = 0;
    for (const player::IoEvent& event : closed.events) {
        if (event.kind != player::IoEvent::Kind::Closed) continue;
        ++closedEvents;
        CHECK(event.key == key);
        CHECK_FALSE(event.error.empty());
    }
    CHECK(closedEvents == 1);
    CHECK_FALSE(reachedKind(closed, player::IoEvent::Kind::Failed));

    // Nothing follows the single acknowledgement: no second Closed and no
    // failure reported after the attempt was reclaimed.
    int laterTerminals = 0;
    waitFor(
        [&] {
            while (auto event = worker.pollControl())
                if (event->kind != player::IoEvent::Kind::Opened &&
                    event->kind != player::IoEvent::Kind::Prepared &&
                    event->kind != player::IoEvent::Kind::SeekCompleted &&
                    event->kind != player::IoEvent::Kind::SelectCompleted)
                    ++laterTerminals;
            return false; // poll for the whole window
        },
        100ms);
    CHECK(laterTerminals == 0);

    // Reclamation is real: the worker serves the next attempt afterwards.
    const player::AttemptKey next = makeKey(34, 1);
    Drained reopened;
    const auto reopenedMedia = openFixture(worker, next, path, reopened);
    REQUIRE(reopenedMedia.has_value());
    CHECK(reopenedMedia->event.key == next);
    worker.close(next);
    CHECK(worker.waitClosed(next, 10000ms));
}

#endif // SILO_HAVE_FFMPEG
