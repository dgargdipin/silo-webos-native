#!/bin/sh
# Host build+test in Docker (this box has no host cmake/gcc).
# Pinned gcc:bookworm (g++ 15.2.0, Debian 12); cmake 3.25.1 apt-installed
# per run (~seconds). Build runs as the host uid/gid via setpriv so
# build-host/ stays host-owned, not root-owned.
# Usage: tools/host-build.sh [extra ctest args...]
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IMAGE='gcc:bookworm@sha256:9ca91b05c7b07d2979f16413e8b2cd6ec8a7c80ffca4121ccab0aeba33f90460'
exec docker run --rm \
  -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" -e HOME=/tmp \
  -v "$REPO:/src" -w /src \
  "$IMAGE" \
  sh -c '
    set -eu
    apt-get update -qq && apt-get install -y -qq --no-install-recommends cmake >/dev/null
    exec setpriv --reuid="$HOST_UID" --regid="$HOST_GID" --clear-groups sh -c '\''
      set -eu
      cmake -S . -B build-host
      cmake --build build-host
      ctest --test-dir build-host --output-on-failure "$@"
    '\'' sh "$@"
  ' sh "$@"
