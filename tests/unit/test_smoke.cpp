#include <doctest.h>

#include "version.hpp"

TEST_CASE("smoke: version string present") {
    CHECK_FALSE(silo::version().empty());
#ifdef SILO_GIT_STAMPED
    // Built from a git checkout: CMake stamped a real `git describe`
    // version, so the "0.0.0-dev" fallback must not be in effect.
    CHECK(silo::version() != "0.0.0-dev");
#endif
}
