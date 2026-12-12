#!/bin/sh
# Build the IPK on Linux with exec bits intact (Task 5).
# ares-package on the Windows laptop loses the executable bit on the
# native binary (node-tar on Windows: everything lands 0664), so the
# installed app cannot exec its main binary. This script assembles
# the same ar-format IPK ares-package produces (verified against its
# output), preserving staging-dir modes. Install still goes through
# the laptop's ares-install.
#
# Usage: tools/package-ipk.sh [STAGING_DIR] [OUT_IPK]
#   STAGING_DIR contains: silo (ELF, +x), appinfo.json, package.json,
#                         icon.png, largeIcon.png, lib/libatomic.so.1
#   Defaults: /tmp/silo-pkg, ./dev.ether.silowebos.native_0.1.0_arm.ipk
set -eu
STAGING=${1:-/tmp/silo-pkg}
OUT=${2:-./dev.ether.silowebos.native_0.1.0_arm.ipk}
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
for f in silo appinfo.json; do
  [ -f "$STAGING/$f" ] || { echo "package-ipk: missing $STAGING/$f" >&2; exit 2; }
done
[ -x "$STAGING/silo" ] || { echo "package-ipk: $STAGING/silo not executable" >&2; exit 2; }
APPID=$(sed -n 's/.*"id"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$STAGING/appinfo.json" | head -n1)
VERSION=$(sed -n 's/.*"version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$STAGING/appinfo.json" | head -n1)
[ -n "$APPID" ] && [ -n "$VERSION" ] || { echo "package-ipk: cannot parse id/version from appinfo.json" >&2; exit 2; }
AR=${AR:-$(command -v ar || echo "$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/bin/arm-webos-linux-gnueabi-ar")}
command -v tar >/dev/null || { echo "package-ipk: missing tar" >&2; exit 2; }
[ -x "$AR" ] || command -v "$AR" >/dev/null || { echo "package-ipk: missing ar ($AR)" >&2; exit 2; }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
DATA="$WORK/data/usr/palm/applications/$APPID"
mkdir -p "$DATA" "$WORK/data/usr/palm/packages/$APPID" "$WORK/control"
cp -R "$STAGING/." "$DATA/"
cat > "$WORK/data/usr/palm/packages/$APPID/packageinfo.json" <<EOF
{
  "id": "$APPID",
  "version": "$VERSION",
  "app": "$APPID"
}
EOF
SIZE=$(du -sk "$WORK/data" | cut -f1)
cat > "$WORK/control/control" <<EOF
Package: $APPID
Version: $VERSION
Section: misc
Priority: optional
Architecture: arm
Installed-Size: $((SIZE * 1024))
Maintainer: N/A <nobody@example.com>
Description: This is a webOS application.
webOS-Package-Format-Version: 2
webOS-Packager-Version: x.y.x
EOF
printf '2.0\n' > "$WORK/debian-binary"
tar czf "$WORK/control.tar.gz" -C "$WORK/control" control
tar czf "$WORK/data.tar.gz" -C "$WORK/data" usr
rm -f "$OUT"
"$AR" cr "$OUT" "$WORK/debian-binary" "$WORK/control.tar.gz" "$WORK/data.tar.gz"
echo "package-ipk: wrote $OUT (id=$APPID version=$VERSION)"
tar tzvf "$WORK/data.tar.gz" | grep -E "applications/$APPID/silo$"
