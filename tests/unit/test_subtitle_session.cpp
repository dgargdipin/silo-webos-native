#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "media/player_session.hpp"
#include "player/media_io_worker.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

using namespace std::chrono_literals;

namespace {

std::string fixture(const std::string& name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/" + name;
        if (std::filesystem::exists(candidate)) return candidate;
    }
    return "";
}

int64_t monoNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Firmware double: the session tests below stop at the start decision, so the
// pipeline is never loaded and every report would be invented. It answers only
// what the session is allowed to ask.
struct IdleAdapter final : player::PipelineAdapter {
    player::PipelineStats st;
    bool load(const player::LoadSpec&, std::string&) override { return false; }
    player::FeedResult feed(const player::Packet&) override { return player::FeedResult::Error; }
    bool unload(int, std::string&) override { return true; }
    bool flush() override { return true; }
    bool play() override { return false; }
    bool pause() override { return false; }
    bool pushEos() override { return false; }
    player::PipelineStats stats() const override { return st; }
};

media::PlaybackRequest request(const std::string& uri) {
    media::PlaybackRequest req;
    req.source.uri = uri;
    req.windowId = "wayland-window";
    return req;
}

bool runUntil(media::PlayerSession& session, const std::function<bool()>& done,
              std::chrono::milliseconds timeout = 15000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (done()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        session.tick(monoNs());
        std::this_thread::sleep_for(1ms);
    }
}

const player::StreamInfo* streamOf(const player::OpenedMedia& media, player::StreamKind kind) {
    for (const player::StreamInfo& info : media.streams)
        if (info.kind == kind) return &info;
    return nullptr;
}

} // namespace

TEST_CASE("m4 session selects subtitles without touching the A/V attempt") {
    const std::string path = fixture("spike-subs.mkv");
    REQUIRE_FALSE(path.empty());
    player::MediaIoWorker worker;
    media::SessionConfig config;
    config.awaitStartDecision = true;
    // The face the subtitle renderer registers: the built-in default is the
    // path the IPK installs, which is not where the test fixtures live.
    config.subtitleFontPath = fixture("DejaVuSans.ttf");
    REQUIRE_FALSE(config.subtitleFontPath.empty());
    media::PlayerSession session(worker, std::make_unique<IdleAdapter>(), config);

    std::string error;
    REQUIRE(session.open(request(path), error));
    REQUIRE(runUntil(session, [&] {
        return session.snapshot().phase == media::SessionPhase::AwaitingStartDecision;
    }));
    const player::StreamInfo* subtitle = streamOf(*session.inventory(), player::StreamKind::Subtitle);
    const player::StreamInfo* video = streamOf(*session.inventory(), player::StreamKind::Video);
    REQUIRE(subtitle != nullptr);
    REQUIRE(video != nullptr);

    REQUIRE(session.selectSubtitle(subtitle->index));
    CHECK(session.subtitleSelection().requested == subtitle->index);
    // Admission is not application: `applied` moves once the worker has installed
    // the track (decoder, face and renderer ready).
    REQUIRE(runUntil(session, [&] {
        return session.subtitleSelection().applied == subtitle->index;
    }));
    CHECK(session.subtitleSelection().appliedKnown);
    CHECK(session.subtitleSelection().revision > 0);
    CHECK(session.subtitleSelection().error.empty());
    // The selection reached the producer as a subtitle-only change: the
    // attempt's A/V identity was not touched, so nothing already handed off was
    // flushed.
    CHECK(worker.subtitleState().streamIndex == subtitle->index);

    // A track that is not a subtitle stream is refused and the previous
    // selection stays applied.
    CHECK_FALSE(session.selectSubtitle(video->index));
    CHECK_FALSE(session.subtitleSelection().error.empty());
    CHECK(session.subtitleSelection().applied == subtitle->index);
    CHECK(session.subtitleState().selected == subtitle->index);

    // The clock is only published from a verified position: nothing has played
    // yet, so it is unknown instead of zero.
    const player::SubtitleClockSample clock = session.subtitleClock();
    CHECK_FALSE(clock.hasPresentation);
    CHECK_FALSE(clock.playing);

    // /state export is a real object with the subtitle facts.
    const std::string json = session.subtitleStateJson();
    CHECK(json.find("\"backend\":") != std::string::npos);
    CHECK(json.find("\"revision\":") != std::string::npos);

    REQUIRE(session.disableSubtitles());
    CHECK(session.subtitleSelection().applied == -1);
    CHECK(session.subtitleState().backend == "none");

    REQUIRE(session.stop(error));
}

TEST_CASE("m4 session refuses a subtitle selection before any media is open") {
    player::MediaIoWorker worker;
    media::PlayerSession session(worker, std::make_unique<IdleAdapter>());
    CHECK_FALSE(session.selectSubtitle(0));
    CHECK_FALSE(session.subtitleSelection().error.empty());
    CHECK_FALSE(session.subtitleClock().hasPresentation);
    // Off is always a truthful state, even when nothing was ever opened.
    CHECK(session.disableSubtitles());
    CHECK(session.subtitleSelection().applied == -1);
    CHECK(session.subtitleState().backend == "none");
}

#endif // SILO_HAVE_FFMPEG
