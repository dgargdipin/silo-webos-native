#!/usr/bin/env bash
# probe-sysroot.sh <sysroot-or-sdk-root> — R11 spec (lead-review-m0.md §5.5):
#   exit 1 graphics/ABI fail, exit 2 graphics OK but media fail, exit 0 both + ELF check.
# Writes ./probe-report.txt. FOUND/MISSING lines carry the resolved path or the reason.
set -u
ARG=${1:?usage: probe-sysroot.sh <sysroot-or-sdk-root>}
REPORT=${PROBE_REPORT:-./probe-report.txt}
: > "$REPORT"
say() { echo "$*" | tee -a "$REPORT"; }

# --- resolve SDK root vs sysroot (buildroot layout: <sdk>/bin, <sdk>/<triple>/sysroot) ---
SDKROOT=$ARG; SYSROOT=$ARG
for cand in "$ARG/arm-webos-linux-gnueabi/sysroot" "$ARG/sysroot"; do
  [ -d "$cand" ] && SYSROOT=$cand && break
done
CXX=${CXX:-}
[ -z "$CXX" ] && for c in "$SDKROOT/bin/arm-webos-linux-gnueabi-g++" "$(dirname "$SYSROOT")/../bin/arm-webos-linux-gnueabi-g++"; do
  [ -x "$c" ] && CXX=$c && break
done
[ -z "$CXX" ] && CXX=$(find "$(dirname "$SYSROOT")" -maxdepth 4 -name 'arm-webos-linux-gnueabi-g++' -type f 2>/dev/null | head -1)
CC=${CXX/g++/gcc}; [ -n "$CXX" ] && [ ! -x "$CC" ] && CC=${CXX%-g++}-gcc
CBIN=""; [ -n "$CXX" ] && CBIN=$(dirname "$CXX")
READELF=$(find "$SDKROOT/bin" "$(dirname "$SYSROOT")/../bin" $CBIN -maxdepth 1 -name '*readelf*' 2>/dev/null | head -1); [ -n "$READELF" ] || READELF=$(command -v readelf || true)
NM=$(find "$SDKROOT/bin" "$(dirname "$SYSROOT")/../bin" $CBIN -maxdepth 1 -name '*nm*' -type f 2>/dev/null | head -1); [ -n "$NM" ] || NM=$(command -v nm || true)
SCANNER=""
for c in "$SDKROOT/bin/wayland-scanner" "$(dirname "$SYSROOT")/../bin/wayland-scanner" "$CBIN/wayland-scanner"; do [ -x "$c" ] && SCANNER=$c && break; done
[ -z "$SCANNER" ] && SCANNER=$(command -v wayland-scanner || true)

FAIL1=0; FAIL2=0
ck1() { if [ -n "$2" ]; then say "FOUND $1 $2"; else say "MISSING $1 ${3:-not found under $SYSROOT}"; FAIL1=$((FAIL1+1)); fi; }
ck2() { if [ -n "$2" ]; then say "FOUND $1 $2"; else say "MISSING $1 ${3:-not found under $SYSROOT}"; FAIL2=$((FAIL2+1)); fi; }
hdr() { # relative header path -> path or empty
  for d in usr/include include; do [ -f "$SYSROOT/$d/$1" ] && { echo "$SYSROOT/$d/$1"; return; }; done
  find "$SYSROOT" -path "*/$1" -type f 2>/dev/null | head -1
}
lib() { # soname glob -> path or empty
  for d in usr/lib lib; do for f in "$SYSROOT/$d"/$1; do [ -e "$f" ] && { echo "$f"; return; }; done; done
  find "$SYSROOT" -name "$1" \( -type f -o -type l \) 2>/dev/null | head -1
}
has_sym() { # lib symbol -> yes/empty (readelf/nm preferred, strings fallback)
  [ -n "$1" ] && [ -e "$1" ] || return
  if [ -n "$READELF" ]; then "$READELF" -W --dyn-syms "$1" 2>/dev/null | grep -qE " $2(@|$)" && { echo yes; return; }; fi
  if [ -n "$NM" ]; then "$NM" -D "$1" 2>/dev/null | grep -qE " $2(@|$)" && { echo yes; return; }; fi
  STRINGS=$(command -v strings || find "$SDKROOT/bin" -maxdepth 1 -name '*strings' -type f 2>/dev/null | head -1)
  [ -n "$STRINGS" ] && "$STRINGS" "$1" 2>/dev/null | grep -qx "$2" && echo yes
}
soname() { [ -n "$1" ] && [ -n "$READELF" ] && "$READELF" -d "$1" 2>/dev/null | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p' | head -1; }

say "SYSROOT $SYSROOT"
say "SDKROOT $SDKROOT"
say "CXX ${CXX:-MISSING}"

# --- exit-1 group: ABI + graphics ---
DM=""; [ -n "$CXX" ] && [ -x "$CXX" ] && DM=$("$CXX" -dumpmachine 2>/dev/null)
DUMP_OK=""; [ "$DM" = "arm-webos-linux-gnueabi" ] && DUMP_OK="$DM"
ck1 compiler-dumpmachine "$DUMP_OK" "expected arm-webos-linux-gnueabi, got '${DM:-no compiler}'"
ck1 wayland-client.h "$(hdr wayland-client.h)"
ck1 wayland-egl.h "$(hdr wayland-egl.h)"
ck1 EGL-egl.h "$(hdr EGL/egl.h)"
ck1 GLES2-gl2.h "$(hdr GLES2/gl2.h)"
L_WL=$(lib 'libwayland-client.so*');      ck1 libwayland-client "$L_WL"
L_EGL=$(lib 'libEGL.so*');                 ck1 libEGL "$L_EGL"
L_GLES=$(lib 'libGLESv2.so*');             ck1 libGLESv2 "$L_GLES"
[ -n "$(has_sym "$L_WL" wl_display_connect)" ] && say "FOUND symbol-wl_display_connect $L_WL" || { say "MISSING symbol-wl_display_connect in ${L_WL:-no lib}"; FAIL1=$((FAIL1+1)); }
[ -n "$(has_sym "$L_EGL" eglGetDisplay)" ] && say "FOUND symbol-eglGetDisplay $L_EGL" || { say "MISSING symbol-eglGetDisplay in ${L_EGL:-no lib}"; FAIL1=$((FAIL1+1)); }
[ -n "$(has_sym "$L_GLES" glClear)" ] && say "FOUND symbol-glClear $L_GLES" || { say "MISSING symbol-glClear in ${L_GLES:-no lib}"; FAIL1=$((FAIL1+1)); }
ck1 webos-shell.xml "$(find "$SYSROOT" -name webos-shell.xml 2>/dev/null | head -1)"
ck1 wayland-scanner "$SCANNER" "wayland-scanner not in SDK bin or host PATH"

# C++20 compile+link with selected compiler, then ELF32-ARM check (rejects host/header-only passes)
if [ -n "$CXX" ] && [ -x "$CXX" ] && [ -n "$(hdr wayland-client.h)" ]; then
  TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
  printf '#include <wayland-client.h>\n#include <EGL/egl.h>\n#include <GLES2/gl2.h>\nint main(){auto*d=wl_display_connect(nullptr);auto e=eglGetDisplay((EGLNativeDisplayType)d);glClear(0x4000);return e==EGL_NO_DISPLAY;}\n' > "$TMP/t.cpp"
  LIBDIRS=""; for d in "$SYSROOT/usr/lib" "$SYSROOT/lib"; do [ -d "$d" ] && LIBDIRS="$LIBDIRS -L$d"; done
  # userland stubs (webos-userland, link-only) are also searched when present beside the SDK
  for d in "$HOME"/webos-sdk/userland/usr/lib "$HOME"/webos-sdk/userland/lib; do [ -d "$d" ] && LIBDIRS="$LIBDIRS -L$d"; done
  if "$CXX" -std=c++20 --sysroot="$SYSROOT" -I"$SYSROOT/usr/include" -I"$SYSROOT/include" "$TMP/t.cpp" $LIBDIRS -lwayland-client -lEGL -lGLESv2 -o "$TMP/t" 2>"$TMP/err"; then
    ELF=$(file "$TMP/t" 2>/dev/null)
    case "$ELF" in *"ELF 32-bit"*ARM*) say "FOUND cxx20-compile-link-elf32-arm $TMP/t : $ELF";; *) say "MISSING cxx20-compile-link-elf32-arm wrong ELF: $ELF"; FAIL1=$((FAIL1+1));; esac
  else say "MISSING cxx20-compile-link-elf32-arm compiler failed: $(head -3 "$TMP/err" | tr '\n' ' ')"; FAIL1=$((FAIL1+1)); fi
else
  say "MISSING cxx20-compile-link-elf32-arm no compiler/header to compile against"; FAIL1=$((FAIL1+1))
fi

# --- exit-2 group: media pipeline ---
ck2 StarfishMediaAPIs.h "$(hdr starfish-media-pipeline/StarfishMediaAPIs.h)"
ck2 customplayer.hpp "$(hdr player-factory/customplayer.hpp)"
ck2 custompipeline.hpp "$(hdr player-factory/custompipeline.hpp)"
ck2 webos-foreign.xml "$(find "$SYSROOT" -name webos-foreign.xml 2>/dev/null | head -1)"
L_P=$(lib 'libplayerAPIs.so*'); L_PF=$(lib 'libpf-1.0.so*')
for pair in "libplayerAPIs:$L_P" "libpf-1.0:$L_PF"; do
  n=${pair%%:*}; p=${pair#*:}
  if [ -n "$p" ]; then say "FOUND $n $p size=$(stat -Lc%s "$p" 2>/dev/null) soname=$(soname "$p")"; else say "MISSING $n not found under $SYSROOT"; FAIL2=$((FAIL2+1)); fi
done
SEG=""
for p in "$L_P" "$L_PF"; do
  [ -n "$p" ] || continue
  if [ -n "$READELF" ]; then "$READELF" -W --dyn-syms "$p" 2>/dev/null | grep -q sendSegmentEvent && SEG="$SEG $p";
  elif command -v strings >/dev/null; then strings "$p" 2>/dev/null | grep -q sendSegmentEvent && SEG="$SEG $p"; fi
done
[ -n "$SEG" ] && say "FOUND symbol-sendSegmentEvent:$SEG" || { say "MISSING symbol-sendSegmentEvent no libplayerAPIs/libpf-1.0 carries it"; FAIL2=$((FAIL2+1)); }

# --- inventory (non-failing) ---
say "INFO WebOSHelpers hdr=$(hdr WebOSHelpers.h) lib=$(lib 'libWebOSHelpers*')"
say "INFO AcbAPI hdr=$(hdr appswitching-control-block/AcbAPI.h) lib=$(lib 'libAcbAPI*')"
say "INFO Luna hdr=$(find "$SYSROOT" -name 'luna-service*.h' -o -name 'LunaService*.h' 2>/dev/null | head -1) lib=$(lib 'liblunaservice*')"
for p in "$L_P" "$L_EGL" "$L_WL"; do [ -n "$p" ] && say "INFO soname $p -> $(soname "$p") needed=$( [ -n "$READELF" ] && "$READELF" -d "$p" 2>/dev/null | sed -n 's/.*NEEDED.*\[\(.*\)\].*/\1/p' | tr '\n' ',' )"; done

if [ "$FAIL1" -gt 0 ]; then say "RESULT exit=1 fail1=$FAIL1 fail2=$FAIL2"; exit 1; fi
if [ "$FAIL2" -gt 0 ]; then say "RESULT exit=2 fail1=$FAIL1 fail2=$FAIL2"; exit 2; fi
say "RESULT exit=0 fail1=0 fail2=0"; exit 0
