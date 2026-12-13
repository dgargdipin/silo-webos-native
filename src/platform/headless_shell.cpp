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
    ShellRuntime runtime(std::chrono::steady_clock::now());
    debugapi::Server server;
    // A valid snapshot exists before the listener starts (pollers must
    // never observe the default empty state).
    server.publishState(runtime.snapshot(0, 0));
    server.setKeyHandler([&runtime](ui::RemoteKey key) { return runtime.enqueue(key); });
    server.setScreenshotProvider([&runtime](std::string& png) {
        // Same paint list the GLES backend draws on device; the host
        // reference rasterizes it deterministically.
        const std::vector<ui::PaintRect> paint = ui::buildShellPaint(
            runtime.shell(), std::chrono::steady_clock::now(), ui::Rgb{0x12, 0x34, 0x56});
        png = encodeFramePng(rasterizeShell(1920, 1080, paint), 1920, 1080);
        return !png.empty();
    });
    if (!server.start(config)) return 2;
    uint64_t frames = 0;
    while (server.running()) {
        server.serviceScreenshot(); // frame-owned: rasterize on this thread
        runtime.step(std::chrono::steady_clock::now());
        server.publishState(runtime.snapshot(++frames, 0));
        std::this_thread::sleep_for(16ms);
    }
    return 0;
}

} // namespace platform
