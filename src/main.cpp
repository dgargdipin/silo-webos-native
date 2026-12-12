#include <iostream>
#include <string>

#include "version.hpp"

#ifdef SILO_HAVE_FFMPEG
#define __STDC_CONSTANT_MACROS // FFmpeg headers require this in C++ (Kodi patch 002)
extern "C" { // FFmpeg 8 headers carry no extern "C" guards (Kodi wraps likewise)
#include <libavutil/avutil.h>
}
#endif

#ifdef TARGET_WEBOS
#include "platform/debug_server.hpp"
#include "platform/surface.hpp"
#endif

int main() {
    std::cout << "silo " << silo::version() << std::endl;
#ifdef SILO_HAVE_FFMPEG
    std::cout << av_version_info() << std::endl;
#endif

#ifdef TARGET_WEBOS
    std::string text = "silo ";
    text += silo::version();
#ifdef SILO_HAVE_FFMPEG
    {
        std::string info = av_version_info();
        std::string token = info.substr(0, info.find_first_of(" \n"));
        text += " ffmpeg ";
        text += token;
    }
#endif
    platform::Surface surface;
    if (!surface.init(text)) {
        std::cerr << "silo: surface init failed" << std::endl;
        return 1;
    }
    platform::DebugServer server;
    if (!server.init())
        std::cerr << "silo: debug server unavailable (frame loop continues)" << std::endl;
    std::cout << "silo: hello frame loop starting" << std::endl;
    for (;;) {
        surface.drawFrame();
        server.poll(surface);
        surface.dispatchEvents(16);
    }
#endif
    return 0;
}
