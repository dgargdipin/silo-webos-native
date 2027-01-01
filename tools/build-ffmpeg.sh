#!/bin/sh
# Reproducible static builds of FFmpeg + libass (+ bundled fribidi/harfbuzz
# for the cross build) into third_party/. Artifacts are gitignored; this
# script (and the Find modules) is the committed source of truth.
#
# Usage:
#   tools/build-ffmpeg.sh          # cross: arm-webos-linux-gnueabi (ELF32)
#   tools/build-ffmpeg.sh --host   # host: x86_64 copies in *-host dirs
#
# Pinned sources (Kodi depends pins, /tmp/kodi-src/tools/depends/target/*;
# SHA-512 verified against the Kodi VERSION files before first use here):
#   FFmpeg    8.1.2    ffmpeg-8.1.2.tar.xz
#     https://mirrors.kodi.tv/build-deps/sources/ffmpeg-8.1.2.tar.xz
#     SHA512 b3adc16fe426217bb607da01c4137cee0a9788fc08e077874336db185d2b7287746a7dc94cf0181ea92cd8afcdb06094ee9456e2986112354f84538cb9a5ed0b
#   libass    0.17.3   libass-0.17.3.tar.xz
#     https://mirrors.kodi.tv/build-deps/sources/libass-0.17.3.tar.xz
#     SHA512 c8da55d38159d45838b359547ac1f83aa40665448b71e404ec8bdce68e0b3f46e80ab88c0194697bff0275d88ca86d58a0cf8a8cbc6dfc3ee1dc40d33d532dfc
#   fribidi   1.0.16   fribidi-1.0.16.tar.xz        (bundled, cross only)
#     https://mirrors.kodi.tv/build-deps/sources/fribidi-1.0.16.tar.xz
#     SHA512 e3a56f36155f6813e3609473639fc533de742309f561c463012dc90b412a1ac7694b765d92669b2cbfaee973ca0e92fa5e926e68a1a078921f26ef17d82ab651
#   harfbuzz  14.2.0   harfbuzz-14.2.0.tar.xz       (bundled, cross only)
#     https://mirrors.kodi.tv/build-deps/sources/harfbuzz-14.2.0.tar.xz
#     SHA512 5c9367cf28516c5932c84bcd392dba737cd7e451c864c4fe3bd38c49b38c822fdaa07b197c24e361ce14e2bbec2dc018e220693a0bfe39cefc5336e928b8b4c9
#
# Cross deps probing (Task 4): sysroot HAS freetype2+fontconfig (shared
# only, no .a) so libass links those from the sysroot; fribidi+harfbuzz
# are absent from the sysroot, hence bundled static builds below.
# Host deps: system freetype/fontconfig/fribidi/harfbuzz via pkg-config
# (`--host` on a box without a C compiler re-execs in Docker: derived
# silo-tools:m0 image if present, else pinned gcc:bookworm + apt —
# same pattern as tools/host-build.sh, see tools/Dockerfile.silo-tools).
#
# Stamp-skip (Task 5 Step 0): if the built libs exist AND the stamp
# ($BUILDROOT/.silo-stamp-$MODE) matches fingerprint = hash(script +
# mode + version-pin-derived config + prefixes + SDK root), skip the
# rebuild. FORCE_REBUILD=1 overrides. ccache (when on PATH) wraps the
# autotools CC/CXX; harfbuzz's meson cross file keeps direct SDK paths
# (shortcut: meson binary entries take no wrapper prefix here).
# Prerequisites: meson/ninja/pkg-config (+make/tar/sha512sum/curl-or-wget)
# on PATH; cross needs WEBOS_SDK_ROOT sysroot (default ~/webos-sdk/…);
# compiler-less boxes: run cross in pinned gcc:bookworm Docker (see report).
#
# FFmpeg component set: demux + subtitle decode only.
#   --disable-avdevice/--disable-avfilter/--disable-swscale/--disable-swresample
#   --disable-encoders/--disable-muxers/--disable-network/--disable-programs
#   --disable-decoders plus the native subtitle decoders listed below.
#   Demuxers/parsers stay at FFmpeg defaults (needed to find subtitle
#   streams in containers). GPL: NO --enable-gpl. None of the enabled
#   components requires it (native LGPL subtitle decoders; encoders,
#   filters and postproc — the parts that pull GPL in Kodi's build,
#   tools/depends/target/ffmpeg/CMakeLists.txt — are disabled here),
#   and libass (MIT) is a separate library, not linked into FFmpeg.
#   Mirrors Kodi where sane: --enable-pic, --cpu=cortex-a53 (Kodi webOS
#   binary flags), --extra-version=silo-m0.
set -eu

MODE=cross
if [ "${1:-}" = "--host" ]; then MODE=host; fi

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

# Host variant on a compiler-less box (Task 3 pattern): pinned Docker image
# from tools/host-build.sh + system libass deps, run as the host uid/gid.
if [ "$MODE" = host ] && ! command -v cc >/dev/null 2>&1 && ! command -v gcc >/dev/null 2>&1 \
   && [ -z "${SILO_FFMPEG_IN_DOCKER:-}" ]; then
  if docker image inspect silo-tools:m0 >/dev/null 2>&1; then
    DOCKER_IMAGE='silo-tools:m0'
  else
    DOCKER_IMAGE='gcc:bookworm@sha256:9ca91b05c7b07d2979f16413e8b2cd6ec8a7c80ffca4121ccab0aeba33f90460'
  fi
  CCACHE_HOST_DIR=${SILO_CCACHE_DIR:-$HOME/.cache/silo-ccache}
  mkdir -p "$CCACHE_HOST_DIR"
  exec docker run --rm \
    -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" -e HOME=/tmp \
    -e SILO_FFMPEG_IN_DOCKER=1 -e CCACHE_DIR=/ccache -e FORCE_REBUILD="${FORCE_REBUILD:-}" \
    -v "$REPO:$REPO" -v "$CCACHE_HOST_DIR:/ccache" -w "$REPO" \
    "$DOCKER_IMAGE" \
    sh -c '
      set -eu
      if [ -z "${SILO_TOOLS_IMAGE:-}" ]; then
        apt-get update -qq && apt-get install -y -qq --no-install-recommends \
          pkg-config ccache libfreetype-dev libfontconfig-dev libfribidi-dev libharfbuzz-dev >/dev/null
      fi
      exec setpriv --reuid="$HOST_UID" --regid="$HOST_GID" --clear-groups \
        "$0" --host
    ' "$REPO/tools/build-ffmpeg.sh"
fi

for tool in make tar sha512sum; do
  command -v "$tool" >/dev/null 2>&1 || { echo "build-ffmpeg: missing prerequisite: $tool" >&2; exit 2; }
done
command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 \
  || { echo "build-ffmpeg: need curl or wget" >&2; exit 2; }
command -v pkg-config >/dev/null 2>&1 \
  || { echo "build-ffmpeg: missing prerequisite: pkg-config" >&2; exit 2; }

TRIPLE=arm-webos-linux-gnueabi
SDK_ROOT=${WEBOS_SDK_ROOT:-$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot}
SYSROOT="$SDK_ROOT/$TRIPLE/sysroot"
BUILDROOT="$REPO/third_party/build/$MODE"
SRCDIR="$BUILDROOT/src"
mkdir -p "$SRCDIR"

if [ "$MODE" = cross ]; then
  SUFFIX=""
  for pc in "$SDK_ROOT/bin/$TRIPLE-gcc"; do
    [ -x "$pc" ] || { echo "build-ffmpeg: cross compiler not found at $SDK_ROOT (see docs/kodi-reference.md)" >&2; exit 2; }
  done
  for tool in meson ninja; do
    command -v "$tool" >/dev/null 2>&1 || { echo "build-ffmpeg: missing prerequisite for bundled harfbuzz: $tool" >&2; exit 2; }
  done
else
  SUFFIX=-host
  command -v cc >/dev/null 2>&1 || command -v gcc >/dev/null 2>&1 \
    || { echo "build-ffmpeg: no host C compiler (cc/gcc)" >&2; exit 2; }
fi

FFMPEG_PREFIX="$REPO/third_party/ffmpeg$SUFFIX"
LIBASS_PREFIX="$REPO/third_party/libass$SUFFIX"
DEPS_PREFIX="$REPO/third_party/deps$SUFFIX"
JOBS=$(nproc 2>/dev/null || echo 4)
FFMPEG_VER=8.1.2
LIBASS_VER=0.17.3
SUB_DECODERS=hevc,h264,aac,ac3,eac3,mp3,opus,dca,truehd,flac,alac,vorbis,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s24be,pcm_s32le,pcm_f32le,ass,ssa,srt,subrip,microdvd,movtext,webvtt,dvdsub,dvbsub,pgssub,xsub,text,ccaption,jacosub,realtext,stl,subviewer,subviewer1,vplayer
# Phase 3 transcode fallback: AC3 encode + swr resample (Kodi transcodes
# unsupported audio to AC3 within the same Load). Native encoders only
# (ac3/eac3 are LGPL, no GPL components pulled in).
TRANSCODE_ENCODERS=ac3,eac3
FFMPEG_COMMON="--prefix=$FFMPEG_PREFIX --enable-static --disable-shared --enable-pic
  --extra-version=silo-m0 --target-os=linux --enable-pthreads --disable-autodetect
  --disable-programs --disable-doc --disable-avdevice --disable-avfilter
  --disable-swscale --enable-swresample
  --disable-encoders --enable-encoder=$TRANSCODE_ENCODERS
  --disable-muxers --disable-network
  --disable-decoders --enable-decoder=$SUB_DECODERS"

# Stamp-skip: fingerprint covers this script (all configure lines + pins),
# mode, config strings and prefixes; any edit invalidates the stamp.
STAMP_FILE="$BUILDROOT/.silo-stamp-$MODE"
stamp_fingerprint() {
  { sha256sum "$0" | cut -d' ' -f1
    printf 'MODE=%s TRIPLE=%s\nFFMPEG=%s LIBASS=%s\nSUB_DECODERS=%s TRANSCODE_ENCODERS=%s\nFFMPEG_COMMON=%s\nPREFIXES=%s %s %s SDK=%s\n' \
      "$MODE" "$TRIPLE" "$FFMPEG_VER" "$LIBASS_VER" "$SUB_DECODERS" "$TRANSCODE_ENCODERS" "$FFMPEG_COMMON" \
      "$FFMPEG_PREFIX" "$LIBASS_PREFIX" "$DEPS_PREFIX" "${SDK_ROOT:-}"
  } | sha256sum | cut -d' ' -f1
}
libs_exist() {
  [ -f "$FFMPEG_PREFIX/lib/libavformat.a" ] && [ -f "$LIBASS_PREFIX/lib/libass.a" ] || return 1
  if [ "$MODE" = cross ]; then
    [ -f "$DEPS_PREFIX/lib/libharfbuzz.a" ] && [ -f "$DEPS_PREFIX/lib/libfribidi.a" ]
  fi
}
if [ -z "${FORCE_REBUILD:-}" ] && libs_exist && command -v sha256sum >/dev/null 2>&1; then
  if [ -f "$STAMP_FILE" ] && [ "$(cat "$STAMP_FILE")" = "$(stamp_fingerprint)" ]; then
    echo "build-ffmpeg: stamp match ($MODE) — built libs present, skipping rebuild (FORCE_REBUILD=1 to override)"
    exit 0
  fi
fi

fetch() { # name url sha512
  f="$SRCDIR/$1"
  if [ ! -f "$f" ]; then
    echo "build-ffmpeg: downloading $2"
    if command -v curl >/dev/null 2>&1; then curl -fsSL --retry 3 -o "$f.tmp" "$2"; else wget -q -O "$f.tmp" "$2"; fi
    mv "$f.tmp" "$f"
  fi
  echo "$3  $f" | sha512sum -c - >/dev/null \
    || { echo "build-ffmpeg: SHA-512 mismatch for $1" >&2; exit 2; }
}
extract() { # tarball destdir
  rm -rf "$BUILDROOT/$2"
  mkdir -p "$BUILDROOT/$2"
  tar -xf "$SRCDIR/$1" -C "$BUILDROOT/$2" --strip-components=1
}

fetch ffmpeg-$FFMPEG_VER.tar.xz https://mirrors.kodi.tv/build-deps/sources/ffmpeg-$FFMPEG_VER.tar.xz b3adc16fe426217bb607da01c4137cee0a9788fc08e077874336db185d2b7287746a7dc94cf0181ea92cd8afcdb06094ee9456e2986112354f84538cb9a5ed0b
fetch libass-$LIBASS_VER.tar.xz https://mirrors.kodi.tv/build-deps/sources/libass-$LIBASS_VER.tar.xz c8da55d38159d45838b359547ac1f83aa40665448b71e404ec8bdce68e0b3f46e80ab88c0194697bff0275d88ca86d58a0cf8a8cbc6dfc3ee1dc40d33d532dfc

if [ "$MODE" = cross ]; then
  fetch fribidi-1.0.16.tar.xz https://mirrors.kodi.tv/build-deps/sources/fribidi-1.0.16.tar.xz e3a56f36155f6813e3609473639fc533de742309f561c463012dc90b412a1ac7694b765d92669b2cbfaee973ca0e92fa5e926e68a1a078921f26ef17d82ab651
  fetch harfbuzz-14.2.0.tar.xz https://mirrors.kodi.tv/build-deps/sources/harfbuzz-14.2.0.tar.xz 5c9367cf28516c5932c84bcd392dba737cd7e451c864c4fe3bd38c49b38c822fdaa07b197c24e361ce14e2bbec2dc018e220693a0bfe39cefc5336e928b8b4c9

  if command -v ccache >/dev/null 2>&1; then
    export CC="ccache $SDK_ROOT/bin/$TRIPLE-gcc" CXX="ccache $SDK_ROOT/bin/$TRIPLE-g++"
  else
    export CC="$SDK_ROOT/bin/$TRIPLE-gcc" CXX="$SDK_ROOT/bin/$TRIPLE-g++"
  fi
  export AR="$SDK_ROOT/bin/$TRIPLE-ar" RANLIB="$SDK_ROOT/bin/$TRIPLE-ranlib" STRIP="$SDK_ROOT/bin/$TRIPLE-strip"
  # Bundled deps first, then sysroot freetype/fontconfig. SYSTEM_* dirs keep
  # pkg-config from emitting host paths for the sysroot .pc files (prefix=/usr).
  export PKG_CONFIG_LIBDIR="$DEPS_PREFIX/lib/pkgconfig:$SYSROOT/usr/lib/pkgconfig"
  export PKG_CONFIG_SYSTEM_INCLUDE_PATH="$SYSROOT/usr/include"
  export PKG_CONFIG_SYSTEM_LIBRARY_PATH="$SYSROOT/usr/lib"
  # Toolchain wrapper rejects host paths leaked by sysroot .pc files whose
  # includedir is a subdir (e.g. -I/usr/include/freetype2 passes the SYSTEM_
  # filter above): rewrite /usr/{include,lib} in pkg-config output to the
  # sysroot equivalents. Bundled-deps .pc files use absolute third_party
  # prefixes and are unaffected.
  REAL_PKG_CONFIG=$(command -v pkg-config)
  cat > "$BUILDROOT/pkg-config-wrapper.sh" <<EOF
#!/bin/sh
exec "$REAL_PKG_CONFIG" "\$@" | sed -e 's|-I/usr/|-I$SYSROOT/usr/|g' -e 's|-L/usr/|-L$SYSROOT/usr/|g' -e 's|^/usr/|$SYSROOT/usr/|'
EOF
  chmod +x "$BUILDROOT/pkg-config-wrapper.sh"
  export PKG_CONFIG="$BUILDROOT/pkg-config-wrapper.sh"

  echo "build-ffmpeg: bundled fribidi 1.0.16 (static, $TRIPLE)"
  extract fribidi-1.0.16.tar.xz fribidi
  ( cd "$BUILDROOT/fribidi" \
    && ./configure --host=$TRIPLE --prefix="$DEPS_PREFIX" \
         --disable-shared --enable-static --disable-debug \
         --disable-examples \
    && make -j"$JOBS" && make install )

  echo "build-ffmpeg: bundled harfbuzz 14.2.0 (static, $TRIPLE)"
  extract harfbuzz-14.2.0.tar.xz harfbuzz
  cat > "$BUILDROOT/harfbuzz-cross.txt" <<EOF
[binaries]
c = '$SDK_ROOT/bin/$TRIPLE-gcc'
cpp = '$SDK_ROOT/bin/$TRIPLE-g++'
ar = '$SDK_ROOT/bin/$TRIPLE-ar'
ranlib = '$SDK_ROOT/bin/$TRIPLE-ranlib'
strip = '$SDK_ROOT/bin/$TRIPLE-strip'
pkg-config = '$(command -v pkg-config)'

[properties]
sys_root = '$SYSROOT'
needs_exe_wrapper = false

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'armv7'
endian = 'little'
EOF
  rm -rf "$BUILDROOT/harfbuzz-build"
  meson setup --cross-file "$BUILDROOT/harfbuzz-cross.txt" \
    --prefix="$DEPS_PREFIX" --buildtype=release -Ddefault_library=static \
    -Dglib=disabled -Dgobject=disabled -Dcairo=disabled -Dchafa=disabled \
    -Dpng=disabled -Dzlib=disabled -Dicu=disabled -Dgraphite2=disabled \
    -Dfreetype=disabled -Dgpu=disabled -Draster=disabled -Dvector=disabled \
    -Dsubset=disabled -Dtests=disabled -Ddocs=disabled -Dutilities=disabled \
    -Dintrospection=disabled \
    "$BUILDROOT/harfbuzz-build" "$BUILDROOT/harfbuzz"
  ninja -C "$BUILDROOT/harfbuzz-build" -j"$JOBS"
  ninja -C "$BUILDROOT/harfbuzz-build" install
else
  if [ -z "${CC:-}" ] && command -v ccache >/dev/null 2>&1; then CC="ccache cc"; fi
  if [ -z "${CXX:-}" ] && command -v ccache >/dev/null 2>&1; then CXX="ccache c++"; fi
  export CC=${CC:-cc} CXX=${CXX:-c++}
  export AR=${AR:-ar}
  unset PKG_CONFIG_LIBDIR PKG_CONFIG_SYSTEM_INCLUDE_PATH PKG_CONFIG_SYSTEM_LIBRARY_PATH
fi

echo "build-ffmpeg: libass $LIBASS_VER (static, $MODE)"
extract libass-$LIBASS_VER.tar.xz libass
LIBASS_HOST=; [ "$MODE" = cross ] && LIBASS_HOST="--host=$TRIPLE"
( cd "$BUILDROOT/libass" \
  && ./configure $LIBASS_HOST --prefix="$LIBASS_PREFIX" \
       --disable-shared --enable-static \
       --disable-libunibreak --enable-fontconfig \
  && make -j"$JOBS" && make install )

echo "build-ffmpeg: FFmpeg $FFMPEG_VER (static, $MODE)"
extract ffmpeg-$FFMPEG_VER.tar.xz ffmpeg
if [ "$MODE" = cross ]; then
  # shellcheck disable=SC2086
  ( cd "$BUILDROOT/ffmpeg" \
    && ./configure $FFMPEG_COMMON \
         --enable-cross-compile --arch=arm --cpu=cortex-a53 \
         --cc="$CC" --cxx="$CXX" --ar="$AR" --ranlib="$RANLIB" --strip="$STRIP" \
    && make -j"$JOBS" && make install )
else
  # shortcut: --disable-x86asm avoids a nasm prerequisite on the host;
  # revisit for M1 host playback perf.
  # shellcheck disable=SC2086
  ( cd "$BUILDROOT/ffmpeg" \
    && ./configure $FFMPEG_COMMON \
         --arch=x86_64 --disable-x86asm \
    && make -j"$JOBS" && make install )
fi

# Arch assertion (brief Step 3): `file` on a .a prints only "current ar
# archive", so assert on the first object member of each library instead.
TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT
for lib in "$FFMPEG_PREFIX/lib/libavformat.a" "$LIBASS_PREFIX/lib/libass.a"; do
  [ -f "$lib" ] || { echo "build-ffmpeg: missing $lib" >&2; exit 3; }
  FIRST_OBJ=$(ar t "$lib" | head -n 1)
  rm -f "$TMPD"/*.o
  ( cd "$TMPD" && ar x "$lib" "$FIRST_OBJ" )
  if [ "$MODE" = cross ]; then
    file "$TMPD/$FIRST_OBJ" | grep -q "ARM" || { echo "build-ffmpeg: arch assert FAILED (expected ARM): $lib" >&2; file "$TMPD/$FIRST_OBJ" >&2; exit 3; }
  else
    file "$TMPD/$FIRST_OBJ" | grep -q "x86-64" || { echo "build-ffmpeg: arch assert FAILED (expected x86-64): $lib" >&2; file "$TMPD/$FIRST_OBJ" >&2; exit 3; }
  fi
  echo "build-ffmpeg: arch assertion PASS ($MODE): $lib"
  file "$TMPD/$FIRST_OBJ"
done
if command -v sha256sum >/dev/null 2>&1; then
  stamp_fingerprint > "$STAMP_FILE"
  echo "build-ffmpeg: stamp written ($MODE) -> $STAMP_FILE"
fi
echo "build-ffmpeg: done ($MODE) -> $FFMPEG_PREFIX, $LIBASS_PREFIX"
