#include <iostream>
#include <string>

#include "version.hpp"

#ifdef SILO_HAVE_FFMPEG
#define __STDC_CONSTANT_MACROS // FFmpeg headers require this in C++ (Kodi patch 002)
extern "C" { // FFmpeg 8 headers carry no extern "C" guards (Kodi wraps likewise)
#include <libavutil/avutil.h>
#include <libavformat/avformat.h>
}
#endif

#ifdef SILO_HAVE_LIBASS
extern "C" {
#include <ass/ass.h>
}
#endif

#ifdef TARGET_WEBOS
#include <cstdlib>

#include "platform/debug_server.hpp"
#include "platform/surface.hpp"
#endif

int main() {
    std::cout << "silo " << silo::version() << std::endl;
#ifdef SILO_HAVE_FFMPEG
    std::cout << av_version_info() << std::endl;
    std::cout << "avformat " << avformat_version() << std::endl;
#endif
#ifdef SILO_HAVE_LIBASS
    std::cout << "libass " << ass_library_version() << std::endl;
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
        text += " avformat ";
        text += std::to_string(avformat_version());
    }
#endif
#ifdef SILO_HAVE_LIBASS
    text += " libass ";
    text += std::to_string(ass_library_version());
#endif
    platform::Surface surface;
    if (!surface.init(text)) {
        std::cerr << "silo: surface init failed" << std::endl;
        return 1;
    }
    // Debug API (Task 6): flag+token gated, loopback unless the LAN flag
    // is also set. Files live in the dev-mode app dir (override with
    // SILO_DEBUG_DIR); no env var substitutes for the files. Device port
    // 9999 (9998 is taken on the TV — Task 5), override SILO_DEBUG_PORT.
    debugapi::Server server;
    {
        const char* dirEnv = std::getenv("SILO_DEBUG_DIR");
        std::string dir = (dirEnv && *dirEnv)
                              ? dirEnv
                              : "/media/developer/apps/usr/palm/applications/dev.ether.silowebos.native";
        const char* portEnv = std::getenv("SILO_DEBUG_PORT");
        uint16_t port = portEnv && *portEnv ? (uint16_t)std::atoi(portEnv) : 9999;
        debugapi::Config cfg = debugapi::loadConfig(dir + "/debugapi.enabled",
                                                    dir + "/debugapi.token",
                                                    dir + "/debugapi.lan", port);
        server.setStateProvider([&surface] {
            debugapi::State s;
            s.route = "hello";
            s.focusedElement = "hello";
            s.elements = {{"surface", "hello", "hello", 0, 0, surface.width(), surface.height(), true}};
            s.width = surface.width();
            s.height = surface.height();
            s.frames = surface.frames();
            s.presentErrors = surface.presentErrors();
            return s;
        });
        server.setScreenshotProvider([&surface](std::string& png) { return surface.captureFramePNG(png); });
        server.setKeyHandler([](const std::string& key) {
            std::cerr << "silo: input key " << key << std::endl;
        });
        if (!server.start(cfg))
            std::cout << "silo: debug server not started (no flag/token; frame loop continues)" << std::endl;
    }
    std::cout << "silo: hello frame loop starting" << std::endl;
    for (;;) {
        surface.drawFrame();
        server.serviceScreenshot(); // EGL-affine capture for /screenshot
        surface.dispatchEvents(16);
    }
#endif
    return 0;
}
