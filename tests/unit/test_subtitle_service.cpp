#include <doctest.h>

#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_LIBASS)

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/playback_evidence.hpp"
#include "player/media_io_worker.hpp"
#include "player/subtitle_service.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

using namespace std::chrono_literals;

namespace {

// ffprobe reports a shared container origin of -23 ms (AAC preroll) in both
// spike-subs.mkv and subs-dense.mkv. Authored timestamps are container times;
// the clock, presented frames and diagnostics use elapsed time.
constexpr int64_t kFixtureOriginMs = -23;
constexpr int64_t kNsPerMs = 1'000'000;
constexpr int64_t kSpikeBottomStartMs = 500 - kFixtureOriginMs;
constexpr int64_t kSpikeBottomEndMs = 2500 - kFixtureOriginMs;
constexpr int64_t kDenseSecondStartMs = 6500 - kFixtureOriginMs;
constexpr int64_t kDenseSecondEndMs = 11000 - kFixtureOriginMs;

std::string fixture(const std::string& name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/" + name;
        if (std::filesystem::exists(candidate)) return candidate;
    }
    return {};
}

player::AttemptKey makeKey(uint64_t session, uint64_t segment = 1) {
    player::AttemptKey key;
    key.session = session;
    key.segment = segment;
    return key;
}

const player::StreamInfo* streamOf(const player::OpenedMedia& media, player::StreamKind kind) {
    for (const player::StreamInfo& info : media.streams)
        if (info.kind == kind) return &info;
    return nullptr;
}

// The frame thread's stand-in: it drains the media the real consumer would feed
// to the pipeline and publishes the clock, so the subtitle worker sees exactly
// the evidence production gives it.
struct Harness {
    player::MediaIoWorker worker;
    std::shared_ptr<player::OpenedMedia> media;
    player::AttemptKey key;
    int video = -1, audio = -1, subtitle = -1;

    bool open(const std::string& path, uint64_t session) {
        key = makeKey(session);
        if (!worker.open(key, path)) return false;
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            while (auto event = worker.pollControl()) {
                if (event->kind == player::IoEvent::Kind::Opened && event->inventory) {
                    media = std::make_shared<player::OpenedMedia>(*event->inventory);
                    const player::StreamInfo* v = streamOf(*media, player::StreamKind::Video);
                    const player::StreamInfo* a = streamOf(*media, player::StreamKind::Audio);
                    const player::StreamInfo* s = streamOf(*media, player::StreamKind::Subtitle);
                    video = v ? v->index : -1;
                    audio = a ? a->index : -1;
                    subtitle = s ? s->index : -1;
                    return true;
                }
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool prepare() {
        player::IoSelection selection;
        selection.video = video;
        selection.audio = audio;
        return worker.prepare(key, selection);
    }

    // Drains the A/V handoff (as the playback core does) until `done` or the
    // deadline: a producer parked on a full lane cannot extract more cues.
    bool pump(const std::function<bool()>& done, std::chrono::milliseconds timeout = 15000ms) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            while (worker.pollPacket(player::StreamKind::Video)) {
            }
            while (worker.pollPacket(player::StreamKind::Audio)) {
            }
            while (worker.pollControl()) {
            }
            if (done()) return true;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(1ms);
        }
    }
};

// The face the app ships; without one a text cue has nothing to rasterise.
player::SubtitleService::Config serviceConfig() {
    player::SubtitleService::Config config;
    config.defaultFontPath = fixture("DejaVuSans.ttf");
    return config;
}

player::SubtitleClockSample clockAt(int64_t ns, bool playing = true) {
    player::SubtitleClockSample sample;
    sample.hasPresentation = true;
    sample.presentationNs = ns;
    sample.playing = playing;
    return sample;
}

bool waitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return done();
}

// The frame thread's two steps for one overlay: take the composed frame, hand it
// to the display owner, and tell the service which serial that owner took. Only
// the second step makes a picture visible, so every test that asserts a cue is
// on screen performs both.
bool takePresented(player::SubtitleService& service, player::SubtitleFrame& out) {
    if (!service.takeFrame(out)) return false;
    service.present(out.renderSerial);
    return true;
}

// A track that carries its own pixels: admissible and installable with no face,
// which is what a lane test that is not about fonts needs.
player::StreamInfo bitmapTrack(int index) {
    player::StreamInfo track;
    track.kind = player::StreamKind::Subtitle;
    track.index = index;
    track.codecName = "pgssub";
    return track;
}

// A producer whose subtitle lane the test scripts: it decides which identity a
// cue carries, so a packet of a superseded identity can be handed to the
// service (the real worker clears its lane at the same instant). It can also
// park the worker inside a lane read, which is the only way to order a second
// admission between an install and the publish that would claim it.
struct ScriptedSubtitleIo final : public player::MediaIo {
    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    // The thread that admitted the selection; the worker is any other thread.
    mutable std::thread::id owner;
    mutable bool parked = false;
    mutable bool releaseRequested = false;
    mutable int parksLeft = 0;
    player::SubtitleIoState state;             // guarded by mutex
    std::deque<player::IoSubtitlePacket> lane; // guarded by mutex

    bool open(player::AttemptKey, std::string) override { return true; }
    bool prepare(player::AttemptKey, player::IoSelection) override { return true; }
    bool seek(player::AttemptKey, int64_t) override { return true; }
    bool select(player::AttemptKey, player::IoSelection) override { return true; }
    std::optional<player::IoEvent> pollControl() override { return std::nullopt; }
    std::optional<player::IoPacket> pollPacket(player::StreamKind) override {
        return std::nullopt;
    }
    bool selectSubtitle(player::AttemptKey key, int streamIndex) override {
        std::lock_guard<std::mutex> lock(mutex);
        owner = std::this_thread::get_id();
        state.key = player::SubtitleKey{key.session, key.segment, state.key.revision + 1};
        state.streamIndex = streamIndex;
        return true;
    }
    std::optional<player::IoSubtitlePacket> pollSubtitlePacket() override {
        std::lock_guard<std::mutex> lock(mutex);
        if (lane.empty()) return std::nullopt;
        player::IoSubtitlePacket out = std::move(lane.front());
        lane.pop_front();
        return out;
    }
    player::SubtitleIoState subtitleState() const override {
        std::unique_lock<std::mutex> lock(mutex);
        if (parksLeft > 0 && std::this_thread::get_id() != owner) {
            if (--parksLeft == 0) parked = true;
            cv.wait(lock, [&] { return releaseRequested; });
        }
        return state;
    }
    void cancel(player::AttemptKey) noexcept override {}
    void close(player::AttemptKey) noexcept override {}

    // Park the worker in its next lane read. The admitting thread is never
    // parked, so a test scripts both sides of the install deterministically.
    void parkWorker() {
        std::lock_guard<std::mutex> lock(mutex);
        parksLeft = 1;
        parked = false;
        releaseRequested = false;
    }
    bool workerParked() const {
        std::lock_guard<std::mutex> lock(mutex);
        return parked;
    }
    void releaseWorker() {
        std::lock_guard<std::mutex> lock(mutex);
        releaseRequested = true;
        cv.notify_all();
    }
    // The lane's own script: identity, counters and queued cues.
    player::SubtitleKey laneKey() const {
        std::lock_guard<std::mutex> lock(mutex);
        return state.key;
    }
    void advanceLaneIdentity() {
        std::lock_guard<std::mutex> lock(mutex);
        state.key.revision += 1;
    }
    void publishLaneCounts(uint64_t produced, uint64_t lastSequence) {
        std::lock_guard<std::mutex> lock(mutex);
        state.produced = produced;
        state.lastSequence = lastSequence;
    }
    void pushLaneCue(player::IoSubtitlePacket packet) {
        std::lock_guard<std::mutex> lock(mutex);
        lane.push_back(std::move(packet));
    }
};

} // namespace

TEST_CASE("subtitle service composes the selected track and reports its state") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 101));
    REQUIRE(harness.subtitle >= 0);

    player::SubtitleService service(harness.worker, serviceConfig());
    const player::StreamInfo& streamInfo = *streamOf(*harness.media, player::StreamKind::Subtitle);
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, streamInfo, result));
    REQUIRE(harness.prepare());
    CHECK(result.error.empty());
    // Admission is not application: the track becomes the selected one when the
    // worker has installed it (decoder, face and renderer ready).
    REQUIRE(waitUntil([&] { return service.state().selected == harness.subtitle; }, 5000ms));

    // Presentation inside the bottom cue (0.523–2.523 s elapsed).
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame frame;
    const bool composed = harness.pump([&] { return takePresented(service, frame) && frame.visible; });

    REQUIRE_MESSAGE(composed, "no visible subtitle frame was composed");
    CHECK(frame.key == service.state().key);
    CHECK(frame.key.revision > 0);
    CHECK(frame.width > 0);
    CHECK(frame.height > 0);
    CHECK_FALSE(frame.rgba.empty());
    CHECK(frame.cueStartMs == kSpikeBottomStartMs);
    CHECK(frame.cueEndMs == kSpikeBottomEndMs);

    const player::SubtitleService::State state = service.state();
    CHECK(state.selected == harness.subtitle);
    CHECK(state.backend == "ass");
    CHECK(state.visible);
    CHECK(state.renderSerial > 0);
    CHECK(state.error == player::SubtitleError::None);
    CHECK(state.clock.hasPresentation);
    // The published rect is the placed overlay, not a guess of one.
    CHECK(state.x == frame.x);
    CHECK(state.y == frame.y);
    CHECK(state.width == frame.width);
    CHECK(state.height == frame.height);
    // The track carries its own script, so nothing was substituted for it.
    CHECK(state.degradation.empty());

    // /state export: the observed facts, and null where nothing was observed.
    const std::string json = player::subtitleStateJson(state);
    CHECK(json.find("\"backend\":\"ass\"") != std::string::npos);
    CHECK(json.find("\"selected\":" + std::to_string(harness.subtitle)) != std::string::npos);
    CHECK(json.find("\"visible\":true") != std::string::npos);
    CHECK(json.find("\"error\":null") != std::string::npos);
    CHECK(json.find("\"revision\":") != std::string::npos);
    CHECK(json.find("\"renderSerial\":") != std::string::npos);
    CHECK(json.find("\"staleRejected\":") != std::string::npos);
    CHECK(json.find("\"rect\":{") != std::string::npos);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("a subtitle selected mid-playback still receives the next cue") {
    // subs-dense.mkv: 60 s, SubRip stream 2, a 4.5 s cue every 6 s from 0.5 s.
    const std::string path = fixture("subs-dense.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 121));
    REQUIRE(harness.subtitle >= 0);
    const player::StreamInfo* track = streamOf(*harness.media, player::StreamKind::Subtitle);
    REQUIRE(track != nullptr);

    // Playback starts with the track off while the consumer takes the media, so
    // the read loop is ahead of the picture when the viewer selects.
    REQUIRE(harness.prepare());
    player::SubtitleService service(harness.worker, serviceConfig());
    service.setClock(clockAt(3000000000));
    REQUIRE(harness.pump([&] { return harness.worker.subtitleState().endOfInput; }));
    REQUIRE(harness.worker.subtitleState().streamIndex == -1);

    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *track, result));
    CHECK(result.error.empty());
    REQUIRE(waitUntil([&] { return service.state().selected == harness.subtitle; }, 5000ms));

    // The next cue begins at 6.523 s elapsed. It is already behind
    // the read position, which must not matter: the selection is served the cues
    // the producer retained instead of being silent until the next read. A frame
    // composed for the clock the selection was installed at (3 s) is skipped: the
    // case is about the cue due at the clock that moved.
    service.setClock(clockAt(7000000000));
    player::SubtitleFrame frame;
    const bool composed = harness.pump(
        [&] {
            player::SubtitleFrame seen;
            while (takePresented(service, seen))
                if (seen.visible && seen.cueStartMs == kDenseSecondStartMs) {
                    frame = seen;
                    return true;
                }
            return false;
        },
        5000ms);
    REQUIRE_MESSAGE(composed, "no cue was composed after a mid-playback selection");
    CHECK(frame.cueStartMs == kDenseSecondStartMs);
    CHECK(frame.cueEndMs == kDenseSecondEndMs);
    CHECK(frame.width > 0);
    CHECK(frame.height > 0);
    CHECK_FALSE(frame.rgba.empty());
    // Pixels, not just a rectangle: the cue was drawn with the packaged face.
    bool drawn = false;
    for (size_t i = 3; i < frame.rgba.size(); i += 4)
        if (frame.rgba[i] != 0) drawn = true;
    CHECK(drawn);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("the diagnostics count packets, decodes and compositions separately") {
    const std::string path = fixture("subs-dense.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 122));
    REQUIRE(harness.subtitle >= 0);
    const player::StreamInfo* track = streamOf(*harness.media, player::StreamKind::Subtitle);
    REQUIRE(track != nullptr);

    player::SubtitleService service(harness.worker, serviceConfig());
    REQUIRE(harness.prepare());

    const player::SubtitleService::State idle = service.state();
    CHECK(idle.diagnostics.packetsRead == 0);
    CHECK(idle.diagnostics.packetsPushed == 0);
    CHECK(idle.diagnostics.packetsDecoded == 0);
    CHECK(idle.diagnostics.composeAttempts == 0);
    CHECK_FALSE(idle.diagnostics.fontLoaded);

    // Read ahead, then select: the three links of the chain are counted by their
    // own author (producer, decoder, compositor), never by one shared counter.
    service.setClock(clockAt(3000000000));
    REQUIRE(harness.pump([&] { return harness.worker.subtitleState().endOfInput; }));
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *track, result));
    service.setClock(clockAt(7000000000));
    // The span being counted is the one the last compose produced at the clock
    // that moved, not a frame the worker composed for the clock it was installed
    // at.
    REQUIRE(harness.pump(
        [&] {
            return service.state().diagnostics.lastCueEndNs == kDenseSecondEndMs * kNsPerMs;
        }, 5000ms));
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }, 5000ms));

    const player::SubtitleService::State::Diagnostics d = service.state().diagnostics;
    // The demuxer read every cue of the file; the selection handed a window of
    // them to the mailbox; the decoder accepted what it was given.
    CHECK(d.packetsRead >= 10);
    CHECK(d.packetsPushed >= 1);
    CHECK(d.packetsPushed <= d.packetsRead);
    CHECK(d.packetsDecoded >= 1);
    CHECK(d.packetsDecoded <= d.packetsPushed);
    CHECK(d.composeAttempts >= 1);
    CHECK(d.cuesActive == 1);
    CHECK(d.fontLoaded);
    CHECK(d.hasCueSpan);
    CHECK(d.lastCueStartNs == kDenseSecondStartMs * kNsPerMs);
    CHECK(d.lastCueEndNs == kDenseSecondEndMs * kNsPerMs);
    CHECK(d.packetsDroppedStale == 0);

    // /state carries them as integers (and null spans until one is composed).
    const nlohmann::json published =
        nlohmann::json::parse(player::subtitleStateJson(service.state()));
    REQUIRE(published.contains("diagnostics"));
    CHECK(published["diagnostics"]["packetsRead"] == d.packetsRead);
    CHECK(published["diagnostics"]["packetsPushed"] == d.packetsPushed);
    CHECK(published["diagnostics"]["packetsDecoded"] == d.packetsDecoded);
    CHECK(published["diagnostics"]["composeAttempts"] == d.composeAttempts);
    CHECK(published["diagnostics"]["cuesActive"] == 1);
    CHECK(published["diagnostics"]["fontLoaded"] == true);
    CHECK(published["diagnostics"]["lastCueStartNs"] == kDenseSecondStartMs * kNsPerMs);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("a stale-key subtitle packet is dropped and counted") {
    ScriptedSubtitleIo io;
    player::SubtitleService service(io, serviceConfig());
    player::StreamInfo track;
    track.kind = player::StreamKind::Subtitle;
    track.index = 2;
    track.codecName = "subrip";
    player::SelectionResult result;
    REQUIRE(service.select(player::AttemptKey{7, 1, 0}, track, result));
    CHECK(result.error.empty());

    // The identity the packet was produced for is superseded before the service
    // reads it (a seek's new segment, on the real producer).
    const player::SubtitleKey stale = io.laneKey();
    io.advanceLaneIdentity();
    REQUIRE(waitUntil([&] { return service.state().revision == io.laneKey().revision; }, 5000ms));
    player::IoSubtitlePacket packet;
    packet.key = stale;
    packet.packet.kind = player::StreamKind::Subtitle;
    packet.packet.streamIndex = 2;
    packet.packet.hasPts = true;
    packet.packet.ptsNs = 1000000000;
    packet.packet.durationNs = 2000000000;
    packet.packet.data =
        std::make_shared<const std::string>("1\n00:00:01,000 --> 00:00:03,000\nSTALE\n");
    io.publishLaneCounts(1, 1);
    io.pushLaneCue(std::move(packet));

    REQUIRE(waitUntil([&] { return service.state().diagnostics.packetsDroppedStale > 0; }, 5000ms));
    const player::SubtitleService::State state = service.state();
    CHECK(state.diagnostics.packetsDroppedStale == 1);
    CHECK(state.diagnostics.packetsRead == 1);
    CHECK(state.diagnostics.packetsPushed == 1);
    // The packet never reached the decoder, so no cue of it can exist.
    CHECK(state.diagnostics.packetsDecoded == 0);
    CHECK(state.cues == 0);
    CHECK_FALSE(state.visible);

    service.stop();
}

TEST_CASE("subtitle service: a paused clock freezes the overlay") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 102));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    // Drain the source first: a cue that arrives later legitimately composes a
    // new frame, and this case is about the clock alone.
    REQUIRE(harness.pump([&] { return harness.worker.subtitleState().endOfInput; }));

    service.setClock(clockAt(900000000, /*playing=*/true));
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }));
    const uint64_t whilePlaying = service.state().renderSerial;
    CHECK(whilePlaying > 0);

    // Paused: the presentation does not move, so the overlay is not recomposed
    // even though the sample was republished (karaoke freezes where it is).
    service.setClock(clockAt(900000000, /*playing=*/false));
    bool recomposed = false;
    const auto deadline = std::chrono::steady_clock::now() + 200ms;
    player::SubtitleFrame paused;
    while (std::chrono::steady_clock::now() < deadline) {
        if (takePresented(service, paused) && paused.renderSerial > whilePlaying) recomposed = true;
        std::this_thread::sleep_for(2ms);
    }
    CHECK_FALSE(recomposed);
    CHECK(service.state().renderSerial == whilePlaying);

    // Playing again: the clock moved, so the overlay is recomposed.
    service.setClock(clockAt(1200000000, /*playing=*/true));
    player::SubtitleFrame resumed;
    REQUIRE(harness.pump([&] {
        return takePresented(service, resumed) && resumed.renderSerial > whilePlaying;
    }, 5000ms));
    CHECK(resumed.visible);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: seek removes the old cue before a new image can appear") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 103));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());

    service.setClock(clockAt(1000000000));
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }));
    const player::SubtitleKey before = frame.key;

    // Seek: the A/V segment advances. The producer also advances the subtitle
    // identity, so the cue on screen belongs to a segment that is gone.
    const player::AttemptKey next = makeKey(103, 2);
    REQUIRE(harness.worker.seek(next, 3000000000));
    // Like the real display owner, withdraw the old clock while the seek is
    // pending. The worker publishes the new key and queues its clear in
    // separate steps. Observe the first delivered frame under the new key,
    // not whether those steps happen to fit in a single host scheduling tick.
    service.setClock({});
    REQUIRE(harness.pump([&] { return service.state().key.segment == next.segment; }));

    player::SubtitleFrame afterSeek;
    REQUIRE(harness.pump([&] { return takePresented(service, afterSeek); }));
    CHECK_FALSE(afterSeek.visible);         // cleared, not the old cue
    CHECK(afterSeek.key.segment == next.segment);
    CHECK(afterSeek.key != before);

    // No frame composed afterwards ever carries the superseded identity.
    bool staleFrame = false;
    player::SubtitleFrame seen;
    while (takePresented(service, seen))
        if (seen.key == before) staleFrame = true;
    CHECK_FALSE(staleFrame);

    service.stop();
    harness.worker.close(next);
    CHECK(harness.worker.waitClosed(next, 10000ms));
}

TEST_CASE("subtitle service: subtitle off clears the overlay") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 104));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }));

    REQUIRE(service.disable(harness.key, result));
    CHECK(result.applied == -1);
    player::SubtitleFrame cleared;
    REQUIRE(harness.pump([&] { return takePresented(service, cleared) && !cleared.visible; }));
    CHECK(service.state().selected == -1);
    CHECK(service.state().backend == "none");
    CHECK_FALSE(service.state().visible);
    CHECK(harness.worker.subtitleState().streamIndex == -1);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: failed initialization retains the previous selection") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 105));
    REQUIRE(harness.prepare());
    const player::StreamInfo* subtitleStream =
        streamOf(*harness.media, player::StreamKind::Subtitle);

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *subtitleStream, result));
    const uint64_t revision = service.state().revision;
    // Let the worker install the selection (it publishes the cleared overlay on
    // install), so a later refused request is the only thing that can set an
    // error state and the check below is not racing the install.
    player::SubtitleFrame installed;
    REQUIRE(harness.pump([&] { return takePresented(service, installed); }));

    // A video track is not a subtitle: refused, previous selection untouched.
    player::SelectionResult refused;
    CHECK_FALSE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Video),
                               refused));
    CHECK_FALSE(refused.error.empty());
    CHECK(refused.applied == harness.subtitle);
    CHECK(service.state().selected == harness.subtitle);
    CHECK(service.state().revision == revision);
    CHECK(harness.worker.subtitleState().streamIndex == harness.subtitle);

    // A codec this build cannot decode is refused for the same reason.
    player::StreamInfo unknown = *subtitleStream;
    unknown.codecName = "no_such_subtitle_codec";
    player::SelectionResult undecodable;
    CHECK_FALSE(service.select(harness.key, unknown, undecodable));
    CHECK_FALSE(undecodable.error.empty());
    CHECK(service.state().selected == harness.subtitle);
    CHECK(service.state().error == player::SubtitleError::NoDecoder);
    CHECK(harness.worker.subtitleState().streamIndex == harness.subtitle);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: an oversized font attachment is a classified error") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 106));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SubtitleError error = player::SubtitleError::None;
    CHECK_FALSE(service.addFont("huge.ttf", std::string(5u * 1024u * 1024u, 'f'), error));
    CHECK(error == player::SubtitleError::Oversized);
    CHECK(service.state().error == player::SubtitleError::Oversized);
    CHECK_FALSE(service.state().errorDetail.empty());

    // A face within the bound is accepted (bounded embedded attachments).
    CHECK(service.addFont("face.ttf", "not-a-real-font", error));
    CHECK(error == player::SubtitleError::None);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: the packaged face is the default the app can pass") {
    // The service is usable with no font configuration at all: the IPK's face is
    // the default, and the application can pass the very face its UI loads.
    const std::string packaged = player::defaultSubtitleFontPath();
    CHECK(packaged.find("DejaVuSans.ttf") != std::string::npos);
    CHECK(player::SubtitleService::Config{}.defaultFontPath == packaged);
}

TEST_CASE("subtitle service: a missing face refuses the selection with a reason") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 112));
    REQUIRE(harness.subtitle >= 0);

    player::SubtitleService::Config config = serviceConfig();
    config.defaultFontPath = "/nonexistent/SiloMissingFace.ttf";
    player::SubtitleService service(harness.worker, config);

    player::SelectionResult result;
    CHECK_FALSE(service.select(harness.key,
                               *streamOf(*harness.media, player::StreamKind::Subtitle), result));
    // The reason names the face, and nothing became selected: an overlay that
    // could never draw a glyph is refused instead of rendering nothing.
    CHECK(result.error.find("SiloMissingFace.ttf") != std::string::npos);
    CHECK(result.applied == -1);
    CHECK_FALSE(result.appliedKnown);
    const player::SubtitleService::State state = service.state();
    CHECK(state.selected == -1);
    CHECK(state.backend == "none");
    CHECK(state.error == player::SubtitleError::NoFont);
    CHECK(state.errorDetail.find("SiloMissingFace.ttf") != std::string::npos);
    CHECK_FALSE(state.visible);
    CHECK(state.renderSerial == 0);
    // The producer was never asked for a track nothing could draw.
    CHECK(harness.worker.subtitleState().streamIndex == -1);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: a font failure is visible, never silent") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 113));

    // A face that exists but is not a face: the admission check cannot tell, and
    // libass then resolves no family from it. The overlay must not look like a
    // cue that is still to come: the reason is published while the plain state
    // stays honest.
    player::SubtitleService::Config config = serviceConfig();
    config.defaultFontPath = fixture("spike3.ass");
    REQUIRE_FALSE(config.defaultFontPath.empty());
    player::SubtitleService service(harness.worker, config);

    player::SelectionResult result;
    REQUIRE(service.select(harness.key,
                           *streamOf(*harness.media, player::StreamKind::Subtitle), result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000)); // inside the fixture's first cue

    REQUIRE(harness.pump([&] { return service.state().error == player::SubtitleError::NoFont; },
                         15000ms));
    const player::SubtitleService::State state = service.state();
    CHECK_FALSE(state.errorDetail.empty());
    CHECK_FALSE(state.visible);
    CHECK(state.renderSerial == 0);
    // The track is still the one selected and its backend still names what runs
    // it; what failed is named in the error, not hidden in an empty overlay.
    CHECK(state.selected == harness.subtitle);
    CHECK(state.backend == "ass");

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: teardown joins the worker with a selection live") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 107));
    {
        player::SubtitleService service(harness.worker, serviceConfig());
        player::SelectionResult result;
        REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                               result));
        REQUIRE(harness.prepare());
        service.setClock(clockAt(1000000000));
        player::SubtitleFrame frame;
        REQUIRE(harness.pump([&] { return takePresented(service, frame); }));
        // Destroyed with work outstanding: the thread is joined, no state is
        // read after it exits (the sanitizer build runs this same case).
    }
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: the bundled face is loaded by the worker on selection") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 108));

    player::SubtitleService service(harness.worker, serviceConfig());
    // Construction returns without touching the face: the worker owns the file,
    // so the frame thread neither blocks on it nor reads it.
    CHECK(service.state().fonts == 0);

    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.pump([&] { return service.state().fonts == 1; }));
    CHECK(service.state().error == player::SubtitleError::None);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: stop joins the worker before the producer closes") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 109));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }));

    // stop() returns only once the worker is joined: the producer it reads from
    // is closed afterwards, so no subtitle thread can touch a torn-down lane.
    CHECK(service.stop());
    CHECK(service.stop()); // idempotent: nothing is joined twice
    // The last state stays readable after the join (evidence survives teardown).
    CHECK(service.state().selected == harness.subtitle);

    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));

    // A joined worker composes nothing more: the overlay stays where it was and
    // no new frame can appear after the join.
    player::SubtitleFrame after;
    while (takePresented(service, after)) {
    }
    const uint64_t serial = service.state().renderSerial;
    std::this_thread::sleep_for(60ms);
    CHECK(service.state().renderSerial == serial);
    CHECK_FALSE(takePresented(service, after));
}

TEST_CASE("subtitle service: a render is published only under the identity it was composed for") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 110));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }));
    // The picture and the identity it is published under are the same one.
    CHECK(frame.key == service.state().key);

    // Seek, and put the clock at a presentation nothing is due at. A frame the
    // worker composed before the seek can therefore only reach this thread as a
    // cleared overlay of the new identity, never as a visible cue of it.
    const player::AttemptKey next = makeKey(110, 2);
    REQUIRE(harness.worker.seek(next, 3000000000));
    service.setClock(clockAt(30000000000));
    player::SubtitleFrame cleared;
    REQUIRE(harness.pump([&] {
        player::SubtitleFrame seen;
        while (takePresented(service, seen))
            if (!seen.visible && seen.key.segment == next.segment) {
                cleared = seen;
                return true;
            }
        return false;
    }));
    CHECK(cleared.key != frame.key);

    for (int i = 0; i < 40; ++i) {
        player::SubtitleFrame seen;
        while (takePresented(service, seen)) {
            CHECK(seen.key.segment == next.segment);
            CHECK_FALSE(seen.visible);
        }
        std::this_thread::sleep_for(5ms);
    }

    service.stop();
    harness.worker.close(next);
    CHECK(harness.worker.waitClosed(next, 10000ms));
}

TEST_CASE("subtitle service: an inactive cue publishes null cue fields without advancing the serial") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 114));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    REQUIRE(harness.pump([&] { return harness.worker.subtitleState().endOfInput; }));

    service.setClock(clockAt(1000000000)); // inside the fixture's first cue
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return takePresented(service, frame) && frame.visible; }));
    const uint64_t composed = service.state().renderSerial;
    REQUIRE(composed > 0);
    const player::SubtitleService::State::Diagnostics shown = service.state().diagnostics;
    CHECK(shown.cuesActive == 1);

    // A presentation no cue covers (the fixture's cues end at 5.5 s): the overlay
    // is withdrawn with null cue fields, and no render is claimed for it.
    service.setClock(clockAt(12000000000));
    player::SubtitleFrame cleared;
    REQUIRE(harness.pump(
        [&] {
            return takePresented(service, cleared) && !cleared.visible &&
                   cleared.renderSerial == composed;
        },
        5000ms));

    const player::SubtitleService::State state = service.state();
    CHECK_FALSE(state.visible);
    CHECK(state.renderSerial == composed);
    // The composition produced no pixels and no cue was in progress: both are
    // counted, and the serial did not move for either.
    CHECK(state.diagnostics.composeEmpty > shown.composeEmpty);
    CHECK(state.diagnostics.composeAttempts > shown.composeAttempts);
    CHECK(state.diagnostics.cuesActive == 0);
    const nlohmann::json published = nlohmann::json::parse(player::subtitleStateJson(state));
    CHECK(published["visible"] == false);
    CHECK(published["cueStartNs"].is_null());
    CHECK(published["cueEndNs"].is_null());
    CHECK(published["rect"].is_null());
    CHECK(published["renderSerial"] == composed);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: a track drawn with the built-in style says so") {
    const std::string path = fixture("spike-webvtt.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 111));
    REQUIRE(harness.subtitle >= 0);

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000));

    // A WebVTT track carries no script of its own, so the built-in style draws
    // it: the substitution is published, never silent.
    REQUIRE(harness.pump([&] { return service.state().degradation == "built_in_style"; }));
    const nlohmann::json published =
        nlohmann::json::parse(player::subtitleStateJson(service.state()));
    CHECK(published["degradation"] == "built_in_style");

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle evidence is published with nulls where unknown") {
    // Nothing selected, nothing observed: every fact is null, and the backend
    // says "none" instead of naming something nothing opened.
    const nlohmann::json published =
        nlohmann::json::parse(player::subtitleStateJson(player::SubtitleService::State{}));
    CHECK(published["selected"].is_null());
    CHECK(published["backend"] == "none");
    CHECK(published["revision"] == 0);
    CHECK(published["clockNs"].is_null());
    CHECK(published["cueStartNs"].is_null());
    CHECK(published["cueEndNs"].is_null());
    CHECK(published["visible"] == false);
    CHECK(published["rect"].is_null()); // no picture, no placement
    CHECK(published["renderSerial"] == 0);
    CHECK(published["staleRejected"] == 0);
    CHECK(published["degradation"].is_null());
    CHECK(published["error"].is_null());
    // The chain counters are published as zeros, not as a missing object: an
    // attempt that read, decoded and composed nothing says so.
    REQUIRE(published.contains("diagnostics"));
    const nlohmann::json& diagnostics = published["diagnostics"];
    for (const char* counter : {"packetsRead", "packetsPushed", "packetsDroppedStale",
                                "packetsDecoded", "cuesActive", "composeAttempts",
                                "composeEmpty"})
        CHECK(diagnostics[counter] == 0);
    CHECK(diagnostics["fontLoaded"] == false);
    CHECK(diagnostics["lastCueStartNs"].is_null());
    CHECK(diagnostics["lastCueEndNs"].is_null());

    // /state.player carries that same object for an attempt that never used
    // subtitles, instead of a missing group or invented values.
    const std::string playerJson = platform::playbackEvidenceJson(
        media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{},
        platform::EvidenceDiagnostics{});
    const nlohmann::json player = nlohmann::json::parse(playerJson);
    REQUIRE(player.contains("subtitles"));
    CHECK(player["subtitles"] == published);
}


TEST_CASE("subtitle service: a selection is applied only after its decoder and face are ready") {
    ScriptedSubtitleIo io;
    player::SubtitleService service(io, serviceConfig());
    const player::AttemptKey key{23, 1, 0};
    // The worker is parked in its next lane read: the admission is published and
    // nothing of it can have been installed yet, so this is not a race.
    io.parkWorker();
    player::SelectionResult result;
    REQUIRE(service.select(key, bitmapTrack(2), result));
    REQUIRE(waitUntil([&] { return io.workerParked(); }, 5000ms));

    // Requested, not applied: the previous state is still the published one and
    // the install in flight is named as such.
    CHECK(result.requested == 2);
    CHECK(result.applied == -1);
    CHECK_FALSE(result.appliedKnown);
    CHECK(result.error.empty());
    const player::SubtitleService::State pending = service.state();
    CHECK(pending.selected == -1);
    CHECK(pending.installing == 2);
    CHECK(pending.backend == "none");

    io.releaseWorker();
    REQUIRE(waitUntil([&] { return service.state().selected == 2; }, 5000ms));
    const player::SubtitleService::State installed = service.state();
    CHECK(installed.installing == -1);
    CHECK(installed.backend == "bitmap");
    CHECK(installed.error == player::SubtitleError::None);
    const nlohmann::json published = nlohmann::json::parse(player::subtitleStateJson(installed));
    CHECK(published["selected"] == 2);
    CHECK(published["installing"].is_null());

    service.stop();
}

TEST_CASE("subtitle service: a replacement selection owns the publish of an install in flight") {
    ScriptedSubtitleIo io;
    player::SubtitleService service(io, serviceConfig());
    const player::AttemptKey key{24, 1, 0};
    io.parkWorker();
    player::SelectionResult first;
    REQUIRE(service.select(key, bitmapTrack(4), first));
    REQUIRE(waitUntil([&] { return io.workerParked(); }, 5000ms));
    CHECK(service.state().selected == -1);
    CHECK(service.state().backend == "none");

    // A replacement arrives while the first install is in flight: the first one
    // can neither be installed nor publish its backend under the new selection.
    player::SelectionResult second;
    REQUIRE(service.select(key, bitmapTrack(5), second));
    CHECK(service.state().backend == "none");
    io.releaseWorker();
    REQUIRE(waitUntil([&] { return service.state().selected == 5; }, 5000ms));
    const player::SubtitleService::State state = service.state();
    CHECK(state.installing == -1);
    CHECK(state.backend == "bitmap");
    CHECK(state.error == player::SubtitleError::None);

    service.stop();
}

TEST_CASE("subtitle service: a selection that fails to install keeps the previous track running") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 125));
    REQUIRE(harness.subtitle >= 0);
    const player::StreamInfo* track = streamOf(*harness.media, player::StreamKind::Subtitle);
    REQUIRE(track != nullptr);

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *track, result));
    REQUIRE(harness.prepare());
    REQUIRE(waitUntil([&] { return service.state().selected == harness.subtitle; }, 5000ms));
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame shown;
    REQUIRE(harness.pump([&] { return takePresented(service, shown) && shown.visible; }));
    REQUIRE(service.state().visible);

    // The same stream, with a header this layer has to drop: the install cannot
    // be ready, so it must not be applied.
    player::StreamInfo broken = *track;
    broken.extradata.assign(300u * 1024u, 'a');
    player::SelectionResult refused;
    REQUIRE(service.select(harness.key, broken, refused));
    REQUIRE(harness.pump(
        [&] { return service.state().error == player::SubtitleError::Oversized; }, 5000ms));

    const player::SubtitleService::State failed = service.state();
    // The running track is still the applied one, with its own backend: the
    // refused selection never claimed it.
    CHECK(failed.selected == harness.subtitle);
    CHECK(failed.backend == "ass");
    CHECK_FALSE(failed.errorDetail.empty());
    // The producer was put back on it, so it keeps receiving cues: the cue due at
    // this clock composes again instead of the track going silent.
    player::SubtitleFrame again;
    REQUIRE(harness.pump([&] { return takePresented(service, again) && again.visible; }, 5000ms));
    CHECK(again.cueStartMs == kSpikeBottomStartMs);
    CHECK(service.state().selected == harness.subtitle);
    // ... and the reason it failed is still published, not overwritten by the
    // restore that followed it.
    CHECK(service.state().error == player::SubtitleError::Oversized);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: the cue count is only published by its owner") {
    const std::string path = fixture("subs-dense.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 126));
    REQUIRE(harness.subtitle >= 0);

    player::SubtitleService service(harness.worker, serviceConfig());
    REQUIRE(harness.prepare());
    service.setClock(clockAt(3000000000));
    REQUIRE(harness.pump([&] { return harness.worker.subtitleState().endOfInput; }));
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));

    // The frame thread reads the count while the worker adds cues to the history
    // it alone writes. Every read is a whole count (no torn value) and it never
    // goes backwards while cues are only being added.
    size_t previous = 0;
    size_t previousSettled = 0;
    bool regressed = false;
    bool settled = false;
    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    while (std::chrono::steady_clock::now() < deadline) {
        const size_t observed = service.state().cues;
        if (observed < previous) regressed = true;
        previous = observed;
        if (observed > 1 && observed == previousSettled) {
            settled = true;
            break;
        }
        previousSettled = observed;
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(regressed);
    CHECK(settled);
    CHECK(previous > 1);
    CHECK(previous <= player::SubtitleService::Config{}.maxCues);
    CHECK(service.state().cues == previous);
    // The count is the history the compositor actually holds, not a second tally.
    CHECK(service.state().cues == service.state().diagnostics.packetsDecoded);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: a withdrawal clears the pixels on the same call") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 127));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame shown;
    REQUIRE(harness.pump([&] { return takePresented(service, shown) && shown.visible; }));
    const uint64_t serial = service.state().renderSerial;

    // The frame thread withdraws: the cleared overlay is the very next frame, on
    // this call, without a clock change and without waiting for the worker.
    service.withdraw();
    CHECK_FALSE(service.state().clock.hasPresentation);
    player::SubtitleFrame cleared;
    REQUIRE(service.takeFrame(cleared));
    CHECK_FALSE(cleared.visible);
    CHECK(cleared.key == service.state().key);
    CHECK(cleared.renderSerial == serial); // a clear is not a render
    CHECK_FALSE(service.state().visible);

    // And a render that was in flight cannot put the cue back afterwards.
    const auto until = std::chrono::steady_clock::now() + 120ms;
    while (std::chrono::steady_clock::now() < until) {
        player::SubtitleFrame seen;
        while (takePresented(service, seen)) CHECK_FALSE(seen.visible);
        CHECK_FALSE(service.state().visible);
        std::this_thread::sleep_for(2ms);
    }

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("subtitle service: visibility requires a display that took the frame") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 128));

    player::SubtitleService service(harness.worker, serviceConfig());
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(1000000000));

    // Composed, and taken by nobody: the pixels are not on screen, so the state
    // says so and names the serial that is missing its presentation.
    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));
    const player::SubtitleService::State composed = service.state();
    CHECK(composed.renderSerial == frame.renderSerial);
    CHECK(composed.presentedSerial != frame.renderSerial);
    CHECK_FALSE(composed.visible);
    const nlohmann::json before = nlohmann::json::parse(player::subtitleStateJson(composed));
    CHECK(before["visible"] == false);
    CHECK(before["rect"].is_null());

    // The display owner took that serial: only now is the cue visible, with its
    // placement and span, and /state shows the serial that carried it.
    service.present(frame.renderSerial);
    const player::SubtitleService::State shown = service.state();
    CHECK(shown.visible);
    CHECK(shown.presentedSerial == frame.renderSerial);
    CHECK(shown.width == frame.width);
    CHECK(shown.cueStartNs == kSpikeBottomStartMs * kNsPerMs);
    const nlohmann::json after = nlohmann::json::parse(player::subtitleStateJson(shown));
    CHECK(after["visible"] == true);
    CHECK(after["presentedSerial"] == frame.renderSerial);
    CHECK(after["rect"]["w"] == frame.width);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

TEST_CASE("the published rect matches the composited bbox") {
    // subs-dense.mkv is a 320x180 video on a 1920x1080 panel: the cue is laid out
    // for the display canvas, and /state publishes that very box, so the drawn
    // quad and the evidence cannot disagree about where the cue is.
    const std::string path = fixture("subs-dense.mkv");
    REQUIRE_FALSE(path.empty());
    Harness harness;
    REQUIRE(harness.open(path, 130));
    REQUIRE(harness.subtitle >= 0);

    player::SubtitleService::Config config = serviceConfig();
    config.displayWidth = 1920;
    config.displayHeight = 1080;
    config.videoWidth = 320;
    config.videoHeight = 180;
    player::SubtitleService service(harness.worker, config);
    player::SelectionResult result;
    REQUIRE(service.select(harness.key, *streamOf(*harness.media, player::StreamKind::Subtitle),
                           result));
    REQUIRE(harness.prepare());
    service.setClock(clockAt(2000000000));

    player::SubtitleFrame frame;
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));
    service.present(frame.renderSerial);

    const player::SubtitleService::State state = service.state();
    REQUIRE(state.visible);
    const nlohmann::json published = nlohmann::json::parse(player::subtitleStateJson(state));
    REQUIRE(published["rect"].is_object());
    CHECK(published["rect"]["x"] == frame.x);
    CHECK(published["rect"]["y"] == frame.y);
    CHECK(published["rect"]["w"] == frame.width);
    CHECK(published["rect"]["h"] == frame.height);
    // The box is display-relative: a bottom-centred line under the panel's
    // midline, in the display's own pixels instead of the 320x180 video's.
    CHECK(frame.y + frame.height / 2 > 1080 / 2);
    CHECK(frame.height > 24);
    CHECK(frame.x + frame.width <= 1920);

    service.stop();
    harness.worker.close(harness.key);
    CHECK(harness.worker.waitClosed(harness.key, 10000ms));
}

#endif // SILO_HAVE_FFMPEG && SILO_HAVE_LIBASS


TEST_CASE("subtitle service: P0-9 controls are published, clamped and keep the track on reset") {
    ScriptedSubtitleIo io;
    player::SubtitleService service(io, serviceConfig());
    const player::AttemptKey key{41, 1, 0};
    player::SubtitleControls requested;
    requested.delayMs = 250; // normalized to 300 (100 ms steps)
    requested.sizeIndex = 9;
    requested.offset = player::SubtitleOffset::Top;
    requested.background = player::SubtitleBackground::Box;
    REQUIRE(service.setControls(requested));
    player::SelectionResult selection;
    REQUIRE(service.select(key, bitmapTrack(2), selection));
    REQUIRE(waitUntil([&] { return service.state().selected == 2; }, 5000ms));
    player::SubtitleService::State state = service.state();
    CHECK(state.controls.delayMs == 300);
    CHECK(state.controls.sizeIndex == 4);
    CHECK(state.controls.sizePx() == 77);
    CHECK(state.controls.offset == player::SubtitleOffset::Top);
    CHECK(state.controls.background == player::SubtitleBackground::Box);
    // A bitmap track's pixels are authored: style rows are disabled with a
    // visible reason, while Delay and Reset remain available.
    CHECK_FALSE(state.styleControlsSupported);
    CHECK(state.styleControlsReason.find("Bitmap") != std::string::npos);

    const nlohmann::json published =
        nlohmann::json::parse(player::subtitleStateJson(state));
    CHECK(published["controls"]["delayMs"] == 300);
    CHECK(published["controls"]["sizePx"] == 77);
    CHECK(published["controls"]["offset"] == "top");
    CHECK(published["controls"]["background"] == "box");
    CHECK(published["controls"]["styleSupported"] == false);
    CHECK(published["controls"]["styleReason"].get<std::string>().find("Bitmap") !=
          std::string::npos);

    // Reset clears every override but keeps the selected track running.
    player::SubtitleControls reset;
    REQUIRE(service.setControls(reset));
    REQUIRE(waitUntil(
        [&] { return service.state().controls.delayMs == 0; }, 5000ms));
    state = service.state();
    CHECK(state.controls == player::SubtitleControls{});
    CHECK(state.selected == 2);
    CHECK(state.backend == "bitmap");
    service.stop();
}

TEST_CASE("subtitle service: authored ASS keeps style rows disabled; plain text supports them") {
    {
        const std::string path = fixture("spike-subs.mkv");
        REQUIRE_FALSE(path.empty());
        Harness harness;
        REQUIRE(harness.open(path, 142));
        REQUIRE(harness.subtitle >= 0);
        player::SubtitleService service(harness.worker, serviceConfig());
        player::SelectionResult result;
        REQUIRE(service.select(harness.key,
                               *streamOf(*harness.media, player::StreamKind::Subtitle), result));
        REQUIRE(harness.prepare());
        REQUIRE(waitUntil([&] { return service.state().selected == harness.subtitle; }, 5000ms));
        player::SubtitleService::State state = service.state();
        CHECK_FALSE(state.styleControlsSupported);
        CHECK(state.styleControlsReason.find("Authored ASS") != std::string::npos);
        // Delay works for authored ASS and Reset keeps the selected subs.
        player::SubtitleControls delay;
        delay.delayMs = 100;
        REQUIRE(service.setControls(delay));
        REQUIRE(waitUntil([&] { return service.state().controls.delayMs == 100; }, 5000ms));
        CHECK(service.state().selected == harness.subtitle);
        REQUIRE(service.setControls(player::SubtitleControls{}));
        REQUIRE(waitUntil([&] { return service.state().controls.delayMs == 0; }, 5000ms));
        CHECK(service.state().selected == harness.subtitle);
        service.stop();
        harness.worker.close(harness.key);
        CHECK(harness.worker.waitClosed(harness.key, 10000ms));
    }
    {
        const std::string path = fixture("spike-webvtt.mkv");
        REQUIRE_FALSE(path.empty());
        Harness harness;
        REQUIRE(harness.open(path, 143));
        REQUIRE(harness.subtitle >= 0);
        player::SubtitleService service(harness.worker, serviceConfig());
        player::SelectionResult result;
        REQUIRE(service.select(harness.key,
                               *streamOf(*harness.media, player::StreamKind::Subtitle), result));
        REQUIRE(harness.prepare());
        REQUIRE(waitUntil([&] { return service.state().selected == harness.subtitle; }, 5000ms));
        const player::SubtitleService::State state = service.state();
        CHECK(state.styleControlsSupported);
        CHECK(state.styleControlsReason.empty());
        service.stop();
        harness.worker.close(harness.key);
        CHECK(harness.worker.waitClosed(harness.key, 10000ms));
    }
}
