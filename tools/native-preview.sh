#!/bin/sh
# Build the native shell on Linux with software GLES. No webOS SDK needed.
set -eu
cd "$(dirname "$0")/.."
if ! docker image inspect silo-tools:m0 >/dev/null 2>&1; then
    docker build -t silo-tools:m0 - < tools/Dockerfile.silo-tools
fi
if ! docker image inspect silo-native-preview:2 >/dev/null 2>&1; then
    docker build -t silo-native-preview:2 - <<'DOCKER'
FROM silo-tools:m0
RUN apt-get update -qq && apt-get install -y --no-install-recommends \
    libegl-dev libgles-dev libgl1-mesa-dri libjpeg-dev libpng-dev libcurl4-openssl-dev python3
DOCKER
fi
cache="${SILO_CCACHE_DIR:-$HOME/.cache/silo-ccache}"
mkdir -p "$cache"
art="$PWD/../silo-webos-tv/web/public/images/collection-templates"
if [ ! -d "$art" ]; then
    art="$PWD/build-qa/demo-art"
    mkdir -p "$art"
fi
publish=''
for arg do
    if [ "$arg" = --live ]; then publish='-p 127.0.0.1:8098:8098'; fi
done
exec docker run --rm --init $publish --cpus=2 --memory=2400m --memory-swap=3g \
    -u "$(id -u):$(id -g)" -e HOME=/tmp -e CCACHE_DIR=/ccache \
    -e SILO_PREVIEW_BIND=0.0.0.0 -v "$cache:/ccache" -v "$PWD:/src" \
    -v "$art:/art:ro" -w /src silo-native-preview:2 sh -ec '
        cmake -S . -B build-preview -G Ninja -DSILO_M2_MESA=ON \
            -DSILO_QUALIFIED_BUILD=OFF -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
        cmake --build build-preview --target silo -j2
        exec python3 -Bu tools/native_preview.py --binary build-preview/silo \
            --out build-preview/screens --art /art "$@"
    ' sh "$@"
