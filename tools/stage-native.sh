#!/bin/sh
# Stage a cross-compiled native binary with its font and non-platform libraries.
set -eu
cd "$(dirname "$0")/.."
stage=${1:?usage: tools/stage-native.sh EMPTY_DIRECTORY}
sdk=${WEBOS_SDK_ROOT:-"$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot"}
root="$sdk/arm-webos-linux-gnueabi"
sys="$root/sysroot/usr"
jpeg="$sys/share/doc/libjpeg-turbo"
if [ -d "$stage" ] && [ -n "$(ls -A "$stage")" ]; then
    echo "Choose an empty staging directory to avoid including stale files." >&2
    exit 2
fi
mkdir -p "$stage/lib" "$stage/licenses" "$stage/fonts"
cp build/silo appinfo.json package.json icon.png largeIcon.png splashBackground.png tests/fixtures/DejaVuSans.ttf \
    docs/fonts/DejaVuSans.LICENSE "$stage/"
if [ -f tests/fixtures/DejaVuSans-Bold.ttf ]; then
    cp tests/fixtures/DejaVuSans-Bold.ttf "$stage/"
fi
if [ -f assets/fonts/Inter-Regular.ttf ]; then
    cp assets/fonts/Inter-*.ttf "$stage/fonts/"
    cp assets/fonts/Inter.LICENSE "$stage/licenses/Inter.LICENSE"
fi
cp -L "$root/lib/libatomic.so.1" "$sys/lib/libjpeg.so.8" "$sys/lib/libpng16.so.16" "$stage/lib/"
cp "$jpeg/LICENSE.md" "$stage/licenses/libjpeg-turbo.md"
cp "$jpeg/README.ijg" "$stage/licenses/"
sed -n '/COPYRIGHT NOTICE, DISCLAIMER, and LICENSE$/,/END OF COPYRIGHT NOTICE/p' \
    "$sys/include/png.h" > "$stage/licenses/libpng.txt"
test -s "$stage/licenses/libpng.txt"
