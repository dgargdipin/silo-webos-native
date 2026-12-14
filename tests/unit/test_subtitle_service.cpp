#include <doctest.h>

#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_LIBASS)

#include <chrono>
#include <filesystem>
#include <functional>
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
    CHECK(result.applied == harness.subtitle);
    CHECK(result.appliedKnown);
    CHECK(result.error.empty());

    // Presentation inside the bottom cue (spike-subs.mkv: 0.5-2.5 s).
    service.setClock(clockAt(1000000000));
    player::SubtitleFrame frame;
    const bool composed = harness.pump([&] { return service.takeFrame(frame) && frame.visible; });

    REQUIRE_MESSAGE(composed, "no visible subtitle frame was composed");
    CHECK(frame.key == service.state().key);
    CHECK(frame.key.revision > 0);
    CHECK(frame.width > 0);
    CHECK(frame.height > 0);
    CHECK_FALSE(frame.rgba.empty());
    CHECK(frame.cueStartMs == 500);
    CHECK(frame.cueEndMs == 2500);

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
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));
    const uint64_t whilePlaying = service.state().renderSerial;
    CHECK(whilePlaying > 0);

    // Paused: the presentation does not move, so the overlay is not recomposed
    // even though the sample was republished (karaoke freezes where it is).
    service.setClock(clockAt(900000000, /*playing=*/false));
    bool recomposed = false;
    const auto deadline = std::chrono::steady_clock::now() + 200ms;
    player::SubtitleFrame paused;
    while (std::chrono::steady_clock::now() < deadline) {
        if (service.takeFrame(paused) && paused.renderSerial > whilePlaying) recomposed = true;
        std::this_thread::sleep_for(2ms);
    }
    CHECK_FALSE(recomposed);
    CHECK(service.state().renderSerial == whilePlaying);

    // Playing again: the clock moved, so the overlay is recomposed.
    service.setClock(clockAt(1200000000, /*playing=*/true));
    player::SubtitleFrame resumed;
    REQUIRE(harness.pump([&] {
        return service.takeFrame(resumed) && resumed.renderSerial > whilePlaying;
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
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));
    const player::SubtitleKey before = frame.key;

    // Seek: the A/V segment advances. The producer also advances the subtitle
    // identity, so the cue on screen belongs to a segment that is gone.
    const player::AttemptKey next = makeKey(103, 2);
    REQUIRE(harness.worker.seek(next, 3000000000));
    CHECK(harness.pump([&] { return service.state().key.segment == next.segment; }));

    player::SubtitleFrame afterSeek;
    CHECK(service.takeFrame(afterSeek));
    CHECK_FALSE(afterSeek.visible);         // cleared, not the old cue
    CHECK(afterSeek.key.segment == next.segment);
    CHECK(afterSeek.key != before);

    // No frame composed afterwards ever carries the superseded identity.
    bool staleFrame = false;
    player::SubtitleFrame seen;
    while (service.takeFrame(seen))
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
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));

    REQUIRE(service.disable(harness.key, result));
    CHECK(result.applied == -1);
    player::SubtitleFrame cleared;
    REQUIRE(harness.pump([&] { return service.takeFrame(cleared) && !cleared.visible; }));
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
    REQUIRE(harness.pump([&] { return service.takeFrame(installed); }));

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
        REQUIRE(harness.pump([&] { return service.takeFrame(frame); }));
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
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));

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
    while (service.takeFrame(after)) {
    }
    const uint64_t serial = service.state().renderSerial;
    std::this_thread::sleep_for(60ms);
    CHECK(service.state().renderSerial == serial);
    CHECK_FALSE(service.takeFrame(after));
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
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));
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
        while (service.takeFrame(seen))
            if (!seen.visible && seen.key.segment == next.segment) {
                cleared = seen;
                return true;
            }
        return false;
    }));
    CHECK(cleared.key != frame.key);

    for (int i = 0; i < 40; ++i) {
        player::SubtitleFrame seen;
        while (service.takeFrame(seen)) {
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
    REQUIRE(harness.pump([&] { return service.takeFrame(frame) && frame.visible; }));
    const uint64_t composed = service.state().renderSerial;
    REQUIRE(composed > 0);

    // A presentation no cue covers (the fixture's cues end at 5.5 s): the overlay
    // is withdrawn with null cue fields, and no render is claimed for it.
    service.setClock(clockAt(12000000000));
    player::SubtitleFrame cleared;
    REQUIRE(harness.pump(
        [&] {
            return service.takeFrame(cleared) && !cleared.visible &&
                   cleared.renderSerial == composed;
        },
        5000ms));

    const player::SubtitleService::State state = service.state();
    CHECK_FALSE(state.visible);
    CHECK(state.renderSerial == composed);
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

    // /state.player carries that same object for an attempt that never used
    // subtitles, instead of a missing group or invented values.
    const std::string playerJson = platform::playbackEvidenceJson(
        media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{},
        platform::EvidenceDiagnostics{});
    const nlohmann::json player = nlohmann::json::parse(playerJson);
    REQUIRE(player.contains("subtitles"));
    CHECK(player["subtitles"] == published);
}

#endif // SILO_HAVE_FFMPEG && SILO_HAVE_LIBASS
