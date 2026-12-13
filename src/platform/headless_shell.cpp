#include "platform/headless_shell.hpp"

#include <chrono>
#include <thread>

#include "platform/frame_png.hpp"
#include "platform/shell_runtime.hpp"
#include "platform/software_frame.hpp"
#include "ui/paint.hpp"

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
        std::vector<ui::PaintCommand> cmds = ui::buildPaintCommands(runtime.shell().root());
        // The device surface is transparent over the TV plane; the host
        // reference frame composites onto an opaque black canvas.
        cmds.insert(cmds.begin(), ui::PaintCommand{ui::Rect{0, 0, 1920, 1080}, ui::Rgb{0, 0, 0}});
        png = encodePng(rasterizeFrame(cmds, 1920, 1080), 1920, 1080);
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
