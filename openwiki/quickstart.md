---
type: guide
title: Silo Native Quickstart
description: Start here for the native webOS Silo port - the product goal and milestone map, how to build and test on the host, run the headless shell, cross-build and package for the TV, and where every other wiki topic lives.
tags: [quickstart, overview, build, webos, milestones]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-0eea3f22804a715ec1dfdbbc
    resource: repo://docs/superpowers/specs/2026-12-13-revised-product-direction.md
  - id: openwiki-source-23775c3de52f3ab95a13cb8b
    resource: repo://README.md
  - id: openwiki-source-d364d949938a433276255c32
    resource: repo://src/main.cpp
  - id: openwiki-source-c440d5d31368973740b1b5bd
    resource: repo://tools/host-build.sh
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Silo Native Quickstart

## What Silo is

Silo is a native C++20 media application for LG webOS televisions. It plays the owner's original media directly - local files, HTTP(S) URLs and optionally Ether - using LG's Starfish media pipeline for hardware decode, with a retained widget tree, deterministic layout and remote-first focus for the UI.

The guiding vision is a premium, remote-first media application that makes discovering and watching personal media effortless while playing original-quality files with the flexibility expected of a serious media player. Three pillars, in priority order:

1. **Playback fidelity and reliability** - preserve the source wherever the hardware permits.
2. **Effortless viewing** - simple navigation, immediate playback, predictable controls.
3. **Source independence** - local media, network libraries and Ether share one playback experience.

The older Silo web app remains a design reference, not the definition of completion.

## Milestone map

| Milestone | Scope |
|---|---|
| M1 - Playback foundation | Recovery baseline + media qualification |
| M2 - Native shell | Widget tree, layout, focus, rendering, debug API, goldens, OpenWiki |
| M3 - Standalone direct player | Sources, player session, HUD, resume - no Ether required |
| M4 - Library and premium experience | Persistent library, SMB, metadata, Home/Detail/Series/Search |
| M5 - Ether and unified discovery | Optional sign-in, catalog, versions, lists, progress sync |
| M6 - Playback depth | Advanced audio/subtitle controls, chapters, preferences, more protocols |
| M7 - Hardening and cutover | Performance, soak, lifecycle, accessibility, final polish |

The full revised direction is [2026-12-13-revised-product-direction.md](../docs/superpowers/specs/2026-12-13-revised-product-direction.md).

## Host build and tests

The workstation has no compiler; everything runs in Docker.

```sh
tools/host-build.sh          # configure + build + ctest in build-host/
tools/run-leak-gate.sh        # ASan/UBSan/LSan + Valgrind, zero findings
```

The host suite covers UI layout, focus, queues, payload schemas, debug API and the golden harness. See [Testing and Qualification Rig](testing/test-rig.md).

## Headless shell

```sh
mkdir -p /tmp/hl && touch /tmp/hl/debugapi.enabled && printf tok > /tmp/hl/debugapi.token
SILO_DEBUG_DIR=/tmp/hl SILO_DEBUG_PORT=0 ./build-host/silo --headless
```

Then query the printed ephemeral port:

```sh
curl -H 'Authorization: Bearer tok' http://127.0.0.1:<port>/state
curl -X POST -H 'Authorization: Bearer tok' -d '{"key":"right"}' http://127.0.0.1:<port>/input
curl -H 'Authorization: Bearer tok' http://127.0.0.1:<port>/screenshot -o frame.png
```

See [Debug API](interfaces/debug-api.md).

## Cross build and package for the TV

```sh
# 1. webOS SDK (see README for the exact asset) and relocate-sdk.sh
# 2. tools/probe-sysroot.sh
# 3. tools/build-ffmpeg.sh            # static FFmpeg + libass
SDKBIN=$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/bin
$SDKBIN/cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/webos-arm.toolchain.cmake \
  -DCMAKE_MAKE_PROGRAM=$SDKBIN/ninja -DCMAKE_BUILD_TYPE=Release
$SDKBIN/cmake --build build          # -> build/silo (ELF32 ARM)
# stage /tmp/silo-pkg (silo, appinfo.json, package.json, icons, libatomic)
tools/package-ipk.sh
```

Install on a dev-mode TV with `ares-install`, launch with `ares-launch`. The debug API stays inert until the flag and token files are present.

## Topic map

- [Native Shell Architecture](architecture/native-shell.md) - widget tree, layout, focus, paint, renderers, frame lifecycle.
- [Focus Rules](concepts/focus-rules.md) - remote-first focus model, OK hold, restoration.
- [Debug API](interfaces/debug-api.md) - `/state`, `/screenshot`, `/input`, gating.
- [Direct Play Architecture](architecture/direct-play.md) - what direct play means, sources, current boundary, planned session architecture.
- [Testing and Qualification Rig](testing/test-rig.md) - host/device gates and what each proves.
- [Known Limitations](status/known-limitations.md) - what is not yet established.

## Repository layout

| Path | Contents |
|---|---|
| `src/player/` | Demuxer, range AVIO, packet queues, Starfish adapter, bitstream, subtitles, audio |
| `src/ui/` | Element tree, layout, focus, shell, paint, bitmap font |
| `src/platform/` | Wayland/EGL surface, debug server, shell runtime, remote input, PNG |
| `tests/unit/` | doctest suite, golden driver and checker |
| `tools/` | Build, packaging, fixtures, TV runner |
| `docs/superpowers/` | Specs, plans and audit trail |
| `openwiki/` | This documentation |

## Related pages

- [Native Shell Architecture](architecture/native-shell.md)
- [Direct Play Architecture](architecture/direct-play.md)
- [Debug API](interfaces/debug-api.md)
- [Focus Rules](concepts/focus-rules.md)
- [Testing and Qualification Rig](testing/test-rig.md)
- [Known Limitations](status/known-limitations.md)
