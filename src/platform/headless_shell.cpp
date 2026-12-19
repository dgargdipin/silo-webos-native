#include "platform/headless_shell.hpp"

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "media/state_worker.hpp"
#include "platform/frame_png.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/display_store.hpp"
#include "ui/theme.hpp"
#include "platform/software_frame.hpp"
#ifdef SILO_HAVE_MESA
#include "platform/mesa_context.hpp"
#include <GLES2/gl2.h>
#include "platform/gles_shell.hpp"
#include "platform/gles_text.hpp"
#endif
#include "ui/paint.hpp"
#include "ui/shell_paint.hpp"

namespace platform {

int runHeadlessShell(const debugapi::Config& config) {
#ifndef SILO_HAVE_MESA
    if (std::getenv("SILO_NATIVE_PREVIEW")) {
        std::fprintf(stderr, "Native preview needs -DSILO_M2_MESA=ON\n");
        return 3;
    }
#endif
    using namespace std::chrono_literals;
    ui::FrameTime frameNow = std::chrono::steady_clock::now();
    // Mirror production: when a state directory is configured, the headless
    // app opens the same sources route instead of the M2 fixture shell, so the
    // QA rehearsal exercises the real navigation.
    std::string sourcesPath;
    std::string displayPath;
    std::unique_ptr<media::StateWorker> stateWorker;
    if (const char* dir = std::getenv("SILO_STATE_DIR"); dir && *dir) {
        // The rehearsal opts into a state directory, so it gets the same
        // worker-owned write path the device uses: the frame loop only adopts
        // what the worker committed.
        media::StateDirectory state;
        state.path = dir;
        state.durable = true;
        stateWorker = std::make_unique<media::StateWorker>(state);
        sourcesPath = std::string(dir) + "/" + media::StateWorker::kSourcesFile;
        displayPath = std::string(dir) + "/" + ui::display_store::kFileName;
        const auto display = ui::display_store::load(displayPath);
        ui::theme::setDisplaySettings(display.settings);
        if (!display.ok) std::fprintf(stderr, "silo: display settings not loaded\n");
    }
    ShellRuntime runtime(frameNow, sourcesPath);
    if (stateWorker) runtime.setSourceStore(stateWorker.get());
    if (!displayPath.empty()) runtime.setDisplaySettingsPersistence(displayPath);
#ifdef SILO_HAVE_MESA
    MesaContext mesa;
    GlesShellPainter surfaces;
    GlesTextPainter text;
    ui::TextEngine engine;
    const bool native = std::getenv("SILO_NATIVE_PREVIEW") != nullptr;
    if (native) {
        if (!mesa.init(1920,1080) || !surfaces.init() || !text.init() ||
            !engine.setFontFile("tests/fixtures/DejaVuSans.ttf")) return 3;
        runtime.setTextEngine(&engine);
        if (const char* dir = std::getenv("SILO_STATE_DIR"); dir && *dir) {
            const std::string base = std::string(dir) + "/";
            auto library = std::make_shared<media::LibraryStore>();
            std::string error;
            if (!library->load(base + "library.json", error) ||
                !library->loadPins(base + "direct_play_pins.json", error)) return 4;
            runtime.setLibrary(library);
            auto settings = ether::loadSettingsFile(base + "ether.json", {});
            if (!settings.ok) return 4;
            runtime.setEtherSession(ether::EtherSession([](const auto& request) {
                return ether::perform(request, {}, request.cancel);
            }, settings.settings));
        }
    }
#endif
    debugapi::Server server;
    // A valid snapshot exists before the listener starts (pollers must
    // never observe the default empty state).
    server.publishState(runtime.snapshot(0, 0));
    server.setKeySubmitHandler([&runtime](ui::RemoteKey key) {
        debugapi::Server::CommandAck ack;
        std::string error;
        ack.id = runtime.submit(ShellRuntime::CommandOp::Key, key, {}, error);
        ack.accepted = ack.id != 0;
        ack.error = error;
        return ack;
    });
    server.setTextHandler([&runtime](const std::string& text, bool done) {
        debugapi::Server::CommandAck ack;
        std::string error;
        ack.id = runtime.submitText(text, done, error);
        ack.accepted = ack.id != 0;
        ack.error = error;
        return ack;
    });
    // Same admission path as the device: /sources queues a frame-owned command
    // and answers 202 + id, never "saved".
    server.setSourceHandler([&runtime](const std::string& uri, bool add) {
        debugapi::Server::CommandAck ack;
        std::string error;
        ack.id = runtime.submit(add ? ShellRuntime::CommandOp::AddSource
                                    : ShellRuntime::CommandOp::RemoveSource,
                                ui::RemoteKey::Enter, uri, error);
        ack.accepted = ack.id != 0;
        ack.error = error;
        return ack;
    });
    server.setCommandLookup([&runtime](std::uint64_t id) -> std::string {
        std::string error;
        std::uint64_t generation = 0;
        const auto state = runtime.completion(id, error, generation);
        const char* name = "pending";
        switch (state) {
            case ShellRuntime::CommandResult::State::Applied: name = "applied"; break;
            case ShellRuntime::CommandResult::State::Rejected: name = "rejected"; break;
            case ShellRuntime::CommandResult::State::Cancelled: name = "cancelled"; break;
            case ShellRuntime::CommandResult::State::Expired: name = "expired"; break;
            case ShellRuntime::CommandResult::State::SessionOnly: name = "session-only"; break;
            case ShellRuntime::CommandResult::State::DurabilityUncertain:
                name = "durability-uncertain";
                break;
            case ShellRuntime::CommandResult::State::NoEffect: name = "no-effect"; break;
            default: break;
        }
        return nlohmann::json{{"id", id}, {"state", name}, {"error", error},
                              {"routeGeneration", generation}}
            .dump();
    });
    server.setScreenshotProvider([&](std::string& png) {
#ifdef SILO_HAVE_MESA
        if (native) return readGlesFramePng(1920,1080,png);
#endif
        // Same paint list the GLES backend draws on device; the host
        // reference rasterizes it deterministically.
        const std::vector<ui::PaintRect> paint =
            runtime.paint(frameNow, ui::theme::surface());
        png = encodeFramePng(rasterizeShell(1920, 1080, paint), 1920, 1080);
        return !png.empty();
    });
    if (!server.start(config)) return 2;
    uint64_t frames = 0;
    while (server.running()) {
        // One sample per frame: advance the frame-owned runtime, then let a
        // waiting capture read THAT frame, then publish its state.
        const ui::FrameTime now = std::chrono::steady_clock::now();
        frameNow = now; // capture reads this same sample, not a later clock
        runtime.step(now);
#ifdef SILO_HAVE_MESA
        if (native) {
            auto frame = runtime.paintFrame(now, ui::theme::surface());
            surfaces.draw(1920,1080,frame.rectangles);
            if (!frame.textOk || !text.sync(engine.atlas())) return 5;
            text.draw(1920,1080,frame.glyphs);
            glFinish(); // pace the surfaceless host like a blocking window swap
        }
#endif
        server.serviceScreenshot(); // rasterizes the just-sampled frame
        server.publishState(runtime.snapshot(++frames, 0));
        std::this_thread::sleep_for(16ms);
    }
    return 0;
}

} // namespace platform
