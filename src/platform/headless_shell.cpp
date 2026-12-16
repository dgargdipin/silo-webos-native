#include "platform/headless_shell.hpp"

#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "media/state_worker.hpp"
#include "platform/frame_png.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/theme.hpp"
#include "platform/software_frame.hpp"
#include "ui/paint.hpp"
#include "ui/shell_paint.hpp"

namespace platform {

int runHeadlessShell(const debugapi::Config& config) {
    using namespace std::chrono_literals;
    ui::FrameTime frameNow = std::chrono::steady_clock::now();
    // Mirror production: when a state directory is configured, the headless
    // app opens the same sources route instead of the M2 fixture shell, so the
    // QA rehearsal exercises the real navigation.
    std::string sourcesPath;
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
    }
    ShellRuntime runtime(frameNow, sourcesPath);
    if (stateWorker) runtime.setSourceStore(stateWorker.get());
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
    server.setScreenshotProvider([&runtime, &frameNow](std::string& png) {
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
        server.serviceScreenshot(); // rasterizes the just-sampled frame
        server.publishState(runtime.snapshot(++frames, 0));
        std::this_thread::sleep_for(16ms);
    }
    return 0;
}

} // namespace platform
