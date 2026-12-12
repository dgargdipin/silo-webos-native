#include <doctest.h>

#include "version.hpp"

TEST_CASE("smoke: version string present") {
    CHECK_FALSE(silo::version().empty());
}
