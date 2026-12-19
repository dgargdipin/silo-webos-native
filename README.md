# Silo — native webOS client

Silo is a C++20 media client for LG webOS. Its Wayland and GLES interface uses
a 1920 × 1080 canvas. The Starfish video pipeline receives the source dimensions
independently. See the [review and device checklist](docs/native-review.md).

## Run the native interface locally

From the repository root on Linux with Docker, use the commands below. This
preview is intentionally not a qualified media build: a clean checkout does
not need the webOS SDK or the bundled FFmpeg/libass archives to browse
the shell.

```sh
tools/native-preview.sh --live
tools/native-preview.sh --smoke
tools/native-preview.sh down enter back up
tools/native-preview.sh --empty
```

Open [the preview](http://127.0.0.1:8098/) with the live command running.
Use arrows, Enter and Escape. Refresh takes a fresh capture after delayed artwork
or data arrives. The other commands write 1920 × 1080 PNGs under
`build-preview/screens/`, with a `routes.json` trace. The smoke command
verifies Home → next visible item → Detail → Versions → Back to the same item.
Run `tools/native-preview.sh --smoke --appearance couch` to rehearse the same
route with the saved Large Text, High Contrast and Reduce Motion presets.
The demo uses a temporary state directory and a
loopback Ether fixture. Optional example images come from the sibling
`silo-webos-tv/web/public/images/collection-templates` directory. No artwork
or demo credentials ship with the IPK. Host snapshots exercise native layout,
input, text and GLES paint. Device playback and timing require an LG TV.

On a Linux host with CMake, Ninja, Python 3 and development packages for
FreeType, EGL, GLES2, curl, JPEG and PNG, the same loop can run without Docker:

```sh
cmake -S . -B build-preview -G Ninja -DSILO_M2_MESA=ON -DSILO_QUALIFIED_BUILD=OFF
cmake --build build-preview --target silo
python3 -B tools/native_preview.py --binary build-preview/silo --smoke --out build-preview/screens
```

Use the separately qualified host and TV builds for media testing. The preview
does not instantiate a Starfish decoder or certify HDMI, Dolby Vision, audio,
the physical remote, or TV frame timing.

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

### 5. Stage and package the IPK

The staging script copies the font, ARM runtime dependencies, artwork codecs
and license files from the repository and SDK. It expects an empty directory.

```sh
stage=$(mktemp -d)
tools/stage-native.sh "$stage"
tools/package-ipk.sh "$stage" build/dev.ether.silowebos.native_0.1.0_arm.ipk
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
