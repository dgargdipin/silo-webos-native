#include <iostream>

#include "version.hpp"

#ifdef SILO_HAVE_FFMPEG
#define __STDC_CONSTANT_MACROS // FFmpeg headers require this in C++ (Kodi patch 002)
extern "C" { // FFmpeg 8 headers carry no extern "C" guards (Kodi wraps likewise)
#include <libavutil/avutil.h>
}
#endif

int main() {
    std::cout << "silo " << silo::version() << '\n';
#ifdef SILO_HAVE_FFMPEG
    std::cout << av_version_info() << '\n';
#endif
    return 0;
}
