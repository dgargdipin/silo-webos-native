#pragma once

#include "platform/debug_server.hpp"

namespace platform {

// Host-only shell entry point (silo --headless): runs the same ShellRuntime
// and debug API as the device, without EGL/Wayland. Blocks until the debug
// server stops; returns the process exit code.
int runHeadlessShell(const debugapi::Config& config);

} // namespace platform
