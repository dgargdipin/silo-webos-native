#pragma once

#include "surface.hpp"

namespace platform {

// Minimal HTTP debug server (Task 5 skeleton; full gating in Task 6).
//   GET /screenshot -> PNG of the current frame (captureFramePNG)
//   GET /state      -> JSON {state, version, width, height, frames, ffmpeg}
// Single-threaded: poll() accepts/handles one request per frame-loop
// iteration. Default port 9999 (9998 is taken on the TV by a Cast
// shell service); override with SILO_DEBUG_PORT.
class DebugServer {
public:
    bool init();
    void poll(Surface& surface);
    int port() const { return port_; }

private:
    int listenFd_ = -1;
    int port_ = 9999;
};

} // namespace platform
