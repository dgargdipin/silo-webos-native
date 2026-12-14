#!/bin/sh
# One device batch: package, install on the TV via the owner desktop, launch,
# then run the standalone-player QA over the debug tunnel.
#
#   tools/device-batch.sh            # install the current build
#   tools/device-batch.sh --no-install
#
# Refuses to claim anything it did not observe: every step prints what it saw,
# and the QA script's exit status is the batch verdict.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$REPO"

DESKTOP=${SILO_DESKTOP:-dgarg@100.74.93.2}
TV_IP=${SILO_TV_IP:-192.168.1.13}
# The player QA registers this link. The tool's own default is deliberately
# unroutable (it only asserts an honest failure), so a batch that means to prove
# playback must name a real one: the desktop range server serves the fixture.
URI=${SILO_DEVICE_URI:-http://192.168.1.16:8768/spike-clear.mkv}
TOKEN=${SILO_DEBUG_TOKEN:-t6token}
IPK=dev.ether.silowebos.native_0.1.0_arm.ipk

say() { echo "device-batch: $*"; }

say "waiting for the desktop ($DESKTOP)"
i=0
until ssh -o ConnectTimeout=8 -o BatchMode=yes "$DESKTOP" "cmd /c echo up" >/dev/null 2>&1; do
  i=$((i + 1)); [ "$i" -gt 120 ] && { say "desktop did not come back"; exit 2; }
  sleep 15
done
say "desktop up"

if [ "${1:-}" != "--no-install" ]; then
  [ -x build/silo ] || { say "no cross build (build/silo missing)"; exit 2; }
  SDKROOT=${SDKROOT:-$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot}
  rm -rf /tmp/silo-pkg && mkdir -p /tmp/silo-pkg/lib
  cp build/silo appinfo.json package.json icon.png largeIcon.png /tmp/silo-pkg/
  cp "$SDKROOT/arm-webos-linux-gnueabi/lib/libatomic.so.1" /tmp/silo-pkg/lib/
  # Production typography travels with the app: the FreeType face the UI loads
  # from its own directory, plus the licence notice the face requires.
  cp tests/fixtures/DejaVuSans.ttf /tmp/silo-pkg/DejaVuSans.ttf
  cp docs/fonts/DejaVuSans.LICENSE /tmp/silo-pkg/DejaVuSans.LICENSE
  tools/package-ipk.sh >/tmp/silo-device-pkg.log 2>&1 || { say "packaging failed"; exit 2; }
  # The packaged font is what the device loads; an IPK without it would fall
  # back to the baked bitmap font, so the batch refuses it here.
  ar p "$IPK" data.tar.gz | tar tzf - | grep -q "DejaVuSans.ttf" \
    || { say "IPK carries no DejaVuSans.ttf"; exit 2; }
  ar p "$IPK" data.tar.gz | tar tzf - | grep -q "DejaVuSans.LICENSE" \
    || { say "IPK carries no font licence notice"; exit 2; }
  say "package: $(sha256sum "$IPK" | cut -d' ' -f1)"
  scp -o ConnectTimeout=10 -o BatchMode=yes "$IPK" "$DESKTOP:C:/Users/dgarg/Downloads/silo-new.ipk" >/dev/null 2>&1 \
    || { say "copy to desktop failed"; exit 2; }
  install_out=$(ssh -o ConnectTimeout=10 -o BatchMode=yes "$DESKTOP" \
    "cmd /c ares-install -d tv C:\\Users\\dgarg\\Downloads\\silo-new.ipk" 2>&1)
  printf '%s\n' "$install_out" | tail -2
  case "$install_out" in
    *Success*) ;;
    *) say "install failed"; exit 2 ;;
  esac
  say "relaunching the app"
  launch_out=$(ssh -o ConnectTimeout=10 -o BatchMode=yes "$DESKTOP" \
    "cmd /c ares-launch -d tv dev.ether.silowebos.native" 2>&1)
  printf '%s\n' "$launch_out" | tail -1
  case "$launch_out" in
    *Launched*) ;;
    *) say "launch failed"; exit 2 ;;
  esac
fi

# Tunnel: local 1997 -> TV 9999 through the desktop.
pkill -f "ssh .*-L 1997:$TV_IP:9999" 2>/dev/null || true
ssh -o BatchMode=yes -o ExitOnForwardFailure=yes -N -L "1997:$TV_IP:9999" "$DESKTOP" >/tmp/silo-tunnel.log 2>&1 &
TUNNEL=$!
trap 'kill $TUNNEL 2>/dev/null || true' EXIT INT TERM
sleep 6
if ! curl -s -f -m 5 -H "Authorization: Bearer $TOKEN" http://127.0.0.1:1997/state >/dev/null; then
  say "debug API did not answer through the tunnel (authenticated readiness)"; exit 2
fi
say "debug API up"

# A batch must start from a defined screen, not from whatever the last person
# left playing: the app may only have been focused, not restarted.
i=0
while [ $i -lt 6 ]; do
  route=$(curl -s -f -m 5 -H "Authorization: Bearer $TOKEN" http://127.0.0.1:1997/state \
          | python3 -c 'import json,sys; print(json.load(sys.stdin).get("route",""))' 2>/dev/null || echo "")
  case "$route" in
    player|detail|add-source)
      curl -s -m 5 -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
           -d '{"key":"back"}' http://127.0.0.1:1997/input >/dev/null || true
      sleep 1 ;;
    *) break ;;
  esac
  i=$((i + 1))
done
say "starting route: ${route:-unknown}"
say "running the standalone-player QA"
python3 tools/tv_assert_player.py --base-url http://127.0.0.1:1997 --token "$TOKEN" \
  --uri "$URI" "$@"
say "batch verdict: $?"
