#!/bin/sh
# Host build+test in Docker (this box has no host cmake/gcc).
# Prefer derived image silo-tools:m0 (tools/Dockerfile.silo-tools:
# digest-pinned gcc:bookworm + cmake/meson/ninja/ccache/file/
# pkg-config preinstalled, one apt run at image build; valgrind is
# NOT preinstalled — see Dockerfile header). Fallback when
# absent: pinned gcc:bookworm (g++ 15.2.0, Debian 12) + per-run apt.
# ccache: host-persisted ~/.cache/silo-ccache (override SILO_CCACHE_DIR)
# bind-mounted at /ccache; wired via CMAKE_*_COMPILER_LAUNCHER unless
# BUILD_ARGS sets a launcher. Warm hits make incremental rebuilds
# near-instant; cold cache behaves like a normal build. Build runs as
# the host uid/gid via setpriv so build-host/ stays host-owned.
#
# Usage:
#   tools/host-build.sh [extra ctest args...]
#   BUILD_ARGS="<cmake configure args>" tools/host-build.sh
#   EXTRA_PACKAGES="<apt packages>"     tools/host-build.sh
#   VALGRIND=1                          tools/host-build.sh
#   DOCKER_ARGS="--security-opt seccomp=unconfined" tools/host-build.sh
#
# DOCKER_ARGS is word-split into `docker run`: TSan calls
# personality(ADDR_NO_RANDOMIZE), which the default Docker seccomp profile
# blocks, so a thread-sanitized build needs seccomp=unconfined.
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
if docker image inspect silo-tools:m0 >/dev/null 2>&1; then
  IMAGE='silo-tools:m0'
else
  IMAGE='gcc:bookworm@sha256:9ca91b05c7b07d2979f16413e8b2cd6ec8a7c80ffca4121ccab0aeba33f90460'
fi
CCACHE_HOST_DIR=${SILO_CCACHE_DIR:-$HOME/.cache/silo-ccache}
mkdir -p "$CCACHE_HOST_DIR"
case "${BUILD_ARGS:-}" in
  *COMPILER_LAUNCHER*) LAUNCH_ARGS='' ;;
  *) LAUNCH_ARGS='-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache' ;;
esac
# Serialize builds across parallel agent lanes and cap the container: the
# host has 2 cores and ~4 GiB RAM, so concurrent builds are what hang it.
LOCK_FILE=${SILO_BUILD_LOCK:-/tmp/silo-host-build.lock}
exec 9>"$LOCK_FILE"
if ! flock -w 3600 9; then
  echo "host-build: timed out waiting for $LOCK_FILE" >&2
  exit 75
fi

exec docker run --rm ${DOCKER_ARGS:-} \
  --cpus="${SILO_BUILD_CPUS:-2}" --memory="${SILO_BUILD_MEMORY:-2g}" \
  --memory-swap="${SILO_BUILD_MEMORY_SWAP:-3g}" \
  -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" -e HOME=/tmp \
  -e BUILD_ARGS="${BUILD_ARGS:-}" -e EXTRA_PACKAGES="${EXTRA_PACKAGES:-}" \
  -e VALGRIND="${VALGRIND:-}" -e LAUNCH_ARGS="$LAUNCH_ARGS" \
  -e SILO_BUILD_DIR="${SILO_BUILD_DIR:-build-host}" \
  -e SILO_BUILD_TARGET="${SILO_BUILD_TARGET:-}" \
  -e CCACHE_DIR=/ccache \
  -v "$REPO:/src" -v "$CCACHE_HOST_DIR:/ccache" -w /src \
  "$IMAGE" \
  sh -c '
    set -eu
    if [ -z "${SILO_TOOLS_IMAGE:-}" ]; then
      apt-get update -qq && apt-get install -y -qq --no-install-recommends cmake ccache libcurl4-openssl-dev $EXTRA_PACKAGES >/dev/null
    elif [ -n "${EXTRA_PACKAGES:-}" ]; then
      apt-get update -qq && apt-get install -y -qq --no-install-recommends libcurl4-openssl-dev $EXTRA_PACKAGES >/dev/null
    fi
    setpriv --reuid="$HOST_UID" --regid="$HOST_GID" --clear-groups sh -c '\''
      set -eu
      export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}"
      export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
      cmake -S . -B "${SILO_BUILD_DIR:-build-host}" $LAUNCH_ARGS $BUILD_ARGS
      # SILO_BUILD_TARGET lets a parallel agent compile only what it owns;
      # the coordinator still runs the full gate at merge time.
      if [ -n "${SILO_BUILD_TARGET:-}" ]; then
        cmake --build "${SILO_BUILD_DIR:-build-host}" --target "$SILO_BUILD_TARGET" \
          --parallel "${SILO_BUILD_JOBS:-2}"
      else
        cmake --build "${SILO_BUILD_DIR:-build-host}" --parallel "${SILO_BUILD_JOBS:-2}"
      fi
      command -v ccache >/dev/null && ccache --show-stats | grep -E "Hits:|Misses:" || true
    '\'' sh
    if [ -n "$VALGRIND" ] && ! command -v valgrind >/dev/null 2>&1; then
      apt-get update -qq && apt-get install -y -qq --no-install-recommends valgrind >/dev/null
    fi
    exec setpriv --reuid="$HOST_UID" --regid="$HOST_GID" --clear-groups sh -c '\''
      set -eu
      export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}"
      export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
      # G0 inventory: an unregistered source/test is dead code, not a pass.
      python3 tools/check_test_inventory.py --self-test
      python3 tools/check_test_inventory.py
      if [ -n "$VALGRIND" ]; then
        SUPP=''
        [ -f tools/valgrind.supp ] && SUPP='--suppressions=./tools/valgrind.supp'
        exec valgrind --leak-check=full --error-exitcode=99 $SUPP "./${SILO_BUILD_DIR:-build-host}/unit" "$@"
      fi
      ctest --test-dir "${SILO_BUILD_DIR:-build-host}" --output-on-failure "$@"
    '\'' sh "$@"
  ' sh "$@"
