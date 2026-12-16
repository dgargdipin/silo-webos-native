// Host model of the V1 playback composite and capture policy: playback clears
// transparent, capture never puts the shell paint or the version texture back
// over the exported video plane.
#include <doctest.h>

#include <filesystem>
#include <fstream>
#include <vector>

#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "platform/surface.hpp"

namespace {

const std::vector<ui::PaintRect> kShellPaint = {
    {ui::Rect{0, 0, 1920, 1080}, ui::Rgb{0x12, 0x34, 0x56}},
    {ui::Rect{96, 136, 168, 104}, ui::Rgb{0x31, 0x54, 0x71}},
};

const std::vector<ui::PaintRect> kHudPaint = {
    {ui::Rect{600, 900, 720, 120}, ui::Rgb{0x10, 0x20, 0x30}},
};

} // namespace

TEST_CASE("v1 playback clear is transparent black") {
    // Premultiplied compositing: alpha 0 with non-zero RGB would add light.
    CHECK(platform::kPlaybackClearR == 0x00);
    CHECK(platform::kPlaybackClearG == 0x00);
    CHECK(platform::kPlaybackClearB == 0x00);
}

TEST_CASE("v1 overlay rects map to their exact pixels") {
    const platform::ClipRect full = platform::clipRect(0, 0, 1920, 1080, 1920, 1080);
    CHECK(full.x0 == -1.0f);
    CHECK(full.y0 == -1.0f);
    CHECK(full.x1 == 1.0f);
    CHECK(full.y1 == 1.0f);

    // y down on the canvas, y up in clip space: the top edge is the larger y.
    const platform::ClipRect q = platform::clipRect(100, 200, 300, 100, 1920, 1080);
    CHECK(q.x0 == doctest::Approx(-1.0f + 2.0f * 100 / 1920));
    CHECK(q.x1 == doctest::Approx(-1.0f + 2.0f * 400 / 1920));
    CHECK(q.y0 == doctest::Approx(1.0f - 2.0f * 300 / 1080));
    CHECK(q.y1 == doctest::Approx(1.0f - 2.0f * 200 / 1080));
    CHECK(q.y1 > q.y0);
}

TEST_CASE("v1 capture after playback redraws nothing") {
    // The shell frame is still the stored paint when playback starts; capture
    // must not replay it (or the version texture) over the video plane.
    const platform::CaptureRedraw redraw =
        platform::captureRedraw(platform::FrameSource::Playback, kShellPaint, {});
    CHECK_FALSE(redraw.versionText);
    CHECK(redraw.paint.empty());
}

TEST_CASE("v1 capture keeps the M2 shell and hello redraw paths") {
    const platform::CaptureRedraw shell =
        platform::captureRedraw(platform::FrameSource::Shell, kHudPaint, {});
    CHECK_FALSE(shell.versionText);
    REQUIRE(shell.paint.size() == kHudPaint.size());
    for (size_t i = 0; i < kHudPaint.size(); ++i) CHECK(shell.paint[i] == kHudPaint[i]);

    const platform::CaptureRedraw hello =
        platform::captureRedraw(platform::FrameSource::Hello, kHudPaint, {});
    CHECK(hello.versionText);
    CHECK(hello.paint.empty());
}

namespace {

constexpr int kCanvasW = 1920;
constexpr int kCanvasH = 1080;

// A rectangle that paints every pixel of the canvas: what must never appear on
// the playback route, because the exported video plane sits below this surface.
bool coversCanvas(const std::vector<ui::PaintRect>& rects) {
    for (const ui::PaintRect& r : rects)
        if (r.rect.x <= 0 && r.rect.y <= 0 && r.rect.w >= kCanvasW && r.rect.h >= kCanvasH)
            return true;
    return false;
}

std::filesystem::path oneSource() {
    namespace fs = std::filesystem;
    const fs::path media = fs::temp_directory_path() / "silo-capture-playback.mkv";
    std::ofstream(media) << "x";
    const fs::path list = fs::temp_directory_path() / "silo-capture-playback.json";
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(media.string(), error));
    REQUIRE(model.save(list.string()).status == media::StoreStatus::Ok);
    return list;
}

// The minimum playback binding: one opened attempt and a running HUD.
platform::PlayerBinding playbackBinding() {
    platform::PlayerBinding b;
    b.open = [](const std::string&, const std::string&, std::string&) {
        return platform::PlayerBinding::OpenState::Opened;
    };
    b.poll = [](std::string&) { return platform::PlayerBinding::OpenState::Opened; };
    b.pause = [](std::string&) { return true; };
    b.resume = [](std::string&) { return true; };
    b.stop = [](const std::string&, std::string&) { return true; };
    b.seekTo = [](std::int64_t, std::string&) { return true; };
    b.active = [] { return true; };
    b.playingObserved = [] { return true; };
    b.hudModel = [] {
        ui::PlayerHudModel model;
        model.title = "Fixture";
        model.positionNs = 60'000'000'000LL;
        model.durationNs = 600'000'000'000LL;
        return model;
    };
    b.evidence = [] { return std::string("{}"); };
    return b;
}

} // namespace

TEST_CASE("no full-screen opaque clear during playback") {
    const auto list = oneSource();
    // enableSources: the real Sources route even without a durable list.
    auto shell = std::make_unique<platform::ShellRuntime>(ui::FrameTime{}, "",
                                                          /*enableSources=*/true);
    // The Sources route with the fixture row focused: Enter opens it. No store
    // is bound, so the add applies in memory and says session-only.
    std::string addError;
    REQUIRE(shell->submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                          (std::filesystem::temp_directory_path() /
                           "silo-capture-playback.mkv").string(),
                          addError) != 0);
    shell->step(ui::FrameTime{});
    REQUIRE(shell->snapshot(0, 0).sources.outcome == "session-only");
    platform::Application app(std::move(shell), playbackBinding());
    // Home is the landing route: Up into the top bar, Right to the Sources
    // tab, Enter to the root, Down into the list, then Enter opens the row.
    const auto key = [&app](ui::RemoteKey k) {
        REQUIRE(app.submit({platform::AppCommand::Kind::Key, k, {}}).accepted);
        app.step(ui::FrameTime{}, platform::WindowState{true, "win-1"});
    };
    key(ui::RemoteKey::Up);
    key(ui::RemoteKey::Right);
    key(ui::RemoteKey::Enter);
    key(ui::RemoteKey::Down);
    key(ui::RemoteKey::Enter);
    REQUIRE(app.snapshot().playerOwnsSurface);
    // The screen route paints its clear first: the checker below is not vacuous.
    const platform::ShellRuntime::RouteFrame screen =
        app.paintFrame(ui::FrameTime{}, ui::Rgb{0x12, 0x34, 0x56});
    CHECK(coversCanvas(screen.rectangles));
    // The playback route never does: the HUD panel and the chapter list are the
    // only things above the video plane.
    const platform::ShellRuntime::RouteFrame overlay = app.overlayFrame(ui::FrameTime{});
    CHECK_FALSE(coversCanvas(overlay.rectangles));
    CHECK_FALSE(overlay.rectangles.empty());
    // And a capture of that frame redraws neither the shell paint nor the clear.
    const platform::CaptureRedraw redraw = platform::captureRedraw(
        platform::FrameSource::Playback, screen.rectangles, screen.glyphs);
    CHECK_FALSE(redraw.versionText);
    CHECK(redraw.paint.empty());
    CHECK(redraw.glyphs.empty());
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(list).replace_extension(".mkv"), ec);
    std::filesystem::remove(list, ec);
}

TEST_CASE("v1 subtitle overlay is uploaded only when its identity or serial changes") {
    // One composed overlay is one upload: the pixels of a serial already in the
    // texture are what the quad draws, so a frozen (paused) overlay is not
    // re-uploaded frame after frame.
    const player::SubtitleKey none;
    const player::SubtitleKey first{1, 1, 3};
    CHECK(platform::subtitleUploadNeeded(none, 0, first, 7));
    CHECK_FALSE(platform::subtitleUploadNeeded(first, 7, first, 7));
    // Serial 0 is "nothing composed": there is no frame to upload.
    CHECK_FALSE(platform::subtitleUploadNeeded(none, 0, first, 0));

    // A new attempt numbers its pictures from its own first one: the same serial
    // under another identity is another picture, never the one already uploaded
    // (otherwise the first frame of a new attempt would draw the previous
    // texture).
    const player::SubtitleKey other{2, 1, 1};
    CHECK(platform::subtitleUploadNeeded(first, 7, other, 7));
    // A new revision of the same attempt likewise.
    const player::SubtitleKey revised{1, 1, 4};
    CHECK(platform::subtitleUploadNeeded(first, 7, revised, 7));
}
