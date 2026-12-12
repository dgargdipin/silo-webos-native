#!/bin/sh
# Host build+test in Docker (this box has no host cmake/gcc).
# Pinned gcc:bookworm (g++ 15.2.0, Debian 12); cmake 3.25.1 apt-installed
# per run (~seconds). Build runs as the host uid/gid via setpriv so
# build-host/ stays host-owned, not root-owned.
#
# Usage:
#   tools/host-build.sh [extra ctest args...]
#   BUILD_ARGS="<cmake configure args>" tools/host-build.sh
#   EXTRA_PACKAGES="<apt packages>"     tools/host-build.sh
#   VALGRIND=1                          tools/host-build.sh
#
# BUILD_ARGS is word-split (POSIX sh) and passed to
# `cmake -S . -B build-host`; each arg must be a single token (no quoted
# values containing spaces -- use e.g. CMAKE_BUILD_TYPE=Debug for -g).
# EXTRA_PACKAGES are apt-installed alongside cmake. VALGRIND=1 installs
# valgrind after the build (its apt deps upgrade glibc, breaking the
# in-image GCC 15.2 headers if installed first) and runs ./build-host/unit
# under `valgrind --leak-check=full --error-exitcode=99` instead of ctest
# (extra args then go to the unit binary).
# Example (sanitizers):
#   BUILD_ARGS="-DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined" \
#     tools/host-build.sh
# CMake caches BUILD_ARGS in build-host/; `rm -rf build-host` to switch
# build variants (plain <-> sanitizer <-> valgrind).
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IMAGE='gcc:bookworm@sha256:9ca91b05c7b07d2979f16413e8b2cd6ec8a7c80ffca4121ccab0aeba33f90460'
exec docker run --rm \
  -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" -e HOME=/tmp \
  -e BUILD_ARGS="${BUILD_ARGS:-}" -e EXTRA_PACKAGES="${EXTRA_PACKAGES:-}" \
  -e VALGRIND="${VALGRIND:-}" \
  -v "$REPO:/src" -w /src \
  "$IMAGE" \
  sh -c '
    set -eu
    apt-get update -qq && apt-get install -y -qq --no-install-recommends cmake $EXTRA_PACKAGES >/dev/null
    setpriv --reuid="$HOST_UID" --regid="$HOST_GID" --clear-groups sh -c '\''
      set -eu
      export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}"
      export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
      cmake -S . -B build-host $BUILD_ARGS
      cmake --build build-host
    '\'' sh
    if [ -n "$VALGRIND" ]; then
      apt-get install -y -qq --no-install-recommends valgrind >/dev/null
    fi
    exec setpriv --reuid="$HOST_UID" --regid="$HOST_GID" --clear-groups sh -c '\''
      set -eu
      export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}"
      export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
      if [ -n "$VALGRIND" ]; then
        exec valgrind --leak-check=full --error-exitcode=99 ./build-host/unit "$@"
      fi
      ctest --test-dir build-host --output-on-failure "$@"
    '\'' sh "$@"
  ' sh "$@"
