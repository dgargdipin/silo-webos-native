#!/bin/sh
# Leak gate for the host suite: ASan/UBSan(+LSan) build + ctest, then
# valgrind over the unit binary. Exits non-zero on any finding
# (sanitizer abort / ctest failure, or valgrind --error-exitcode=99).
# Thin wrapper over tools/host-build.sh (same Docker image/ccache);
# each phase wipes build-host/ because CMake caches BUILD_ARGS there
# and switching variants needs a clean configure (see host-build.sh).
#
# Usage:
#   tools/run-leak-gate.sh
#   PLANTED_LEAK=1 tools/run-leak-gate.sh   # negative proof: must FAIL
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$REPO"

PLANT_ARG=''
if [ "${PLANTED_LEAK:-}" = "1" ]; then
  PLANT_ARG='-DSILO_PLANTED_LEAK=ON'
fi
# A planted run caches SILO_PLANTED_LEAK=ON in build-host/ (option());
# never leave it behind for the next default build to reuse.
trap '[ -z "$PLANT_ARG" ] || rm -rf build-host' EXIT

echo '== leak gate phase 1/2: ASan/UBSan/LSan build + ctest =='
rm -rf build-host
BUILD_ARGS="-DCMAKE_BUILD_TYPE=Debug -DSILO_SANITIZE=address,undefined $PLANT_ARG" \
  tools/host-build.sh

echo '== leak gate phase 2/2: valgrind over unit binary =='
rm -rf build-host
BUILD_ARGS="-DCMAKE_BUILD_TYPE=Debug $PLANT_ARG" VALGRIND=1 \
  tools/host-build.sh

echo 'LEAK GATE PASS'
