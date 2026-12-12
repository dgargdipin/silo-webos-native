# Silo — native webOS client

C++20 native webOS TV app (`dev.ether.silowebos.native`). M0 proves the
toolchain: cross-compiled hello frame (Wayland/EGL) + flag/token-gated
debug server, static FFmpeg/libass, IPK packaging. See `progress.md` (M0
exit record) and `docs/superpowers/plans/2026-12-11-native-cpp-m0-toolchain.md`.

Vendored single-header deps are pinned in `third_party/MANIFEST.md`;
FFmpeg/libass are **not** vendored — `tools/build-ffmpeg.sh` fetches and
builds them (pinned SHA-512s in that script's header).

## Clean-checkout build — cross (webOS ARM)

Prereq: Docker (for the host tooling; the cross compiler itself comes
from the SDK below).

### 1. Install the webOS SDK

`openlgtv/buildroot-nc4` release `2026.11-webos`, x86_64 asset
`arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz` from
<https://github.com/openlgtv/buildroot-nc4/releases/download/2026.11-webos/arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz>
(SHA-256 `6037927d651a0ee7721337af5ee23f015cde5cfac298cd457db9d5f3df6c56f6`).
Extract to `~/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/` and run
`./relocate-sdk.sh` inside it. Full provenance: `docs/kodi-reference.md`
§ SDK provenance. Override location with `WEBOS_SDK_ROOT` (env or
`-DWEBOS_SDK_ROOT=...`).

### 2. Probe the sysroot

```sh
bash tools/probe-sysroot.sh ~/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot
# exit 0 = graphics + media + C++20 compile/link all OK (writes ./probe-report.txt)
```

### 3. Build FFmpeg + libass (static, cross)

```sh
tools/build-ffmpeg.sh   # arm-webos-linux-gnueabi → third_party/{ffmpeg,libass,deps}
```

### 4. Configure + build (cross)

```sh
SDKBIN=$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/bin
$SDKBIN/cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/webos-arm.toolchain.cmake \
  -DCMAKE_MAKE_PROGRAM=$SDKBIN/ninja -DCMAKE_BUILD_TYPE=Release
$SDKBIN/cmake --build build   # → build/silo (ELF32 ARM EABI5)
```

Cross configure is **fatal** if FFmpeg/libass are missing (run step 3);
`src/main.cpp` calls `avformat_version()` / `ass_library_version()`, so
the final link provably consumes both static archives.

### 5. Stage `/tmp/silo-pkg` and package the IPK

`tools/package-ipk.sh` takes a staging dir (default `/tmp/silo-pkg`)
containing: `silo` (ELF, executable), `appinfo.json`, `package.json`,
`icon.png`, `largeIcon.png`, `lib/libatomic.so.1`.

```sh
SDKROOT=$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot
rm -rf /tmp/silo-pkg && mkdir -p /tmp/silo-pkg/lib
cp build/silo appinfo.json package.json icon.png largeIcon.png /tmp/silo-pkg/
cp "$SDKROOT/arm-webos-linux-gnueabi/lib/libatomic.so.1" /tmp/silo-pkg/lib/
tools/package-ipk.sh   # → ./dev.ether.silowebos.native_0.1.0_arm.ipk
```

Install/launch still go through the laptop's `ares-install -d tv` /
`ares-launch` (the script only assembles the IPK on Linux, preserving
exec bits — see its header).

## Host build + tests

```sh
tools/host-build.sh          # Docker (silo-tools:m0 or pinned gcc:bookworm): configure+build+ctest in build-host/
tools/run-leak-gate.sh       # ASan/UBSan/LSan ctest + Valgrind over the unit binary (must exit 0)
tools/build-ffmpeg.sh --host # optional: host FFmpeg/libass (silently skipped with a warning if absent)
```

Host builds do not require FFmpeg/libass (warning only) and print
whatever version lines are available (`build-host/silo`).
