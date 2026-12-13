#include "platform/headless_shell.hpp"

#include <chrono>
#include <thread>

#include "platform/shell_runtime.hpp"

namespace platform {

int runHeadlessShell(const debugapi::Config& config) {
    using namespace std::chrono_literals;
    ShellRuntime runtime(std::chrono::steady_clock::now());
    debugapi::Server server;
    // A valid snapshot exists before the listener starts (pollers must
    // never observe the default empty state).
    server.publishState(runtime.snapshot(0, 0));
    server.setKeyHandler([&runtime](ui::RemoteKey key) { return runtime.enqueue(key); });
    if (!server.start(config)) return 2;
    uint64_t frames = 0;
    while (server.running()) {
        runtime.step(std::chrono::steady_clock::now());
        server.publishState(runtime.snapshot(++frames, 0));
        std::this_thread::sleep_for(16ms);
    }
    return 0;
}

} // namespace platform
