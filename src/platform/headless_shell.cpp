#include "platform/headless_shell.hpp"

#include <chrono>
#include <thread>

#include "platform/frame_png.hpp"
#include "platform/shell_runtime.hpp"
#include "platform/software_frame.hpp"
#include "ui/paint.hpp"
#include "ui/shell_paint.hpp"

namespace platform {

int runHeadlessShell(const debugapi::Config& config) {
    using namespace std::chrono_literals;
    ui::FrameTime frameNow = std::chrono::steady_clock::now();
    ShellRuntime runtime(frameNow);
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
    server.setScreenshotProvider([&runtime, &frameNow](std::string& png) {
        // Same paint list the GLES backend draws on device; the host
        // reference rasterizes it deterministically.
        const std::vector<ui::PaintRect> paint = ui::buildShellPaint(
            runtime.shell(), frameNow, ui::Rgb{0x12, 0x34, 0x56});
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
