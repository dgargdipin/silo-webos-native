#pragma once

#include <string_view>

// Stamped by CMake from `git describe` via SILO_VERSION (see CMakeLists.txt);
// fallback keeps the header usable standalone (e.g. tarball builds).
#ifndef SILO_VERSION
#define SILO_VERSION "0.0.0-dev"
#endif

namespace silo {
inline std::string_view version() { return SILO_VERSION; }
}  // namespace silo
