#include <doctest.h>

#include "version.hpp"

#ifdef PLANTED_LEAK
#include <cstdlib>
// Gate negative proof (tools/run-leak-gate.sh): leaked on purpose,
// only compiled when SILO_PLANTED_LEAK=ON; default builds never see it.
TEST_CASE("planted leak: malloc without free") {
    void* p = std::malloc(64);
    CHECK(p != nullptr);
}
#endif

TEST_CASE("smoke: version string present") {
    CHECK_FALSE(silo::version().empty());
#ifdef SILO_GIT_STAMPED
    // Built from a git checkout: CMake stamped a real `git describe`
    // version, so the "0.0.0-dev" fallback must not be in effect.
    CHECK(silo::version() != "0.0.0-dev");
#endif
}
