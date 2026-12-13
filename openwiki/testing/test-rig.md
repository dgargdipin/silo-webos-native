---
type: testing
title: Testing and Qualification Rig
description: How Silo is verified - the Docker host suite, sanitizer and Valgrind leak gates, golden rect/image harness, opt-in Mesa llvmpipe renderer check, ARM cross build, device evidence runner and fast on-TV loop, and the rule that host evidence never becomes a TV claim.
tags: [testing, qualification, sanitizers, goldens, mesa, webos]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-d44494ef3e497fea81240ef8
    resource: repo://CMakeLists.txt
  - id: openwiki-source-eccbcac2ff6d1f093a5d021e
    resource: repo://src/platform/debug_server.cpp
  - id: openwiki-source-f93de186642c444683c536e4
    resource: repo://tests/unit/check_shell_goldens.py
  - id: openwiki-source-7a69c2a3bbba8f2edd8f2e59
    resource: repo://tests/unit/shell_golden_driver.cpp
  - id: openwiki-source-c440d5d31368973740b1b5bd
    resource: repo://tools/host-build.sh
  - id: openwiki-source-0217fb4679104a20ee6a7202
    resource: repo://tools/run-leak-gate.sh
  - id: openwiki-source-c76fd649e69e47890bf92efc
    resource: repo://tools/tv_run.py
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Testing and Qualification Rig

## Purpose and scope

This page separates what each verification layer can prove. The cheapest layers run on every change; hardware qualification is separate and evidence-based.

## Host gates

### Docker host suite

`tools/host-build.sh` builds and runs the host suite inside Docker (`silo-tools:m0` when present, otherwise a digest-pinned `gcc:bookworm`), because the workstation itself has no compiler. ccache is bind-mounted for fast incremental builds; output stays host-owned. Extra CMake arguments and apt packages are passed via `BUILD_ARGS` and `EXTRA_PACKAGES`.

The suite is doctest-based (`tests/unit/`, registered with CTest as `unit`) and includes negative cases, concurrency cases, exact layout rects, focus transitions, payload schemas, queue semantics and the debug API over real loopback sockets.

### Sanitizer and leak gates

`tools/run-leak-gate.sh` runs two phases and exits non-zero on any finding:

1. ASan + UBSan + LSan build and test.
2. Valgrind over the unit binary with `--leak-check=full --error-exitcode=99`.

Documented suppressions live in `tools/valgrind.supp`. A correct run ends with `LEAK GATE PASS`.

### Golden rect and image harness

`silo_shell_golden` (host-only) writes deterministic candidates on an explicit clock:

- `home.rects.json` - preorder `{id, rect, visible}` for the Home layout fixture.
- `shell-initial.png`, `shell-right-60ms.png`, `shell-right-settled.png` - shell frames.

`check_shell_goldens.py` runs the driver and compares: rects structurally, PNGs by decoded RGBA pixels exactly, reporting the first differing pixel and the count. It never updates the expected baseline; reviewed baselines are staged manually (compressed with zlib to keep the repo small). A deliberately displaced rect or changed pixel must fail - that negative check is part of the gate.

### Mesa llvmpipe experiment

Opt-in (`-DSILO_M2_MESA=ON` plus EGL/GLES/Mesa packages), this compiles the *same* `gles_shell.cpp` the device uses into a surfaceless-EGL pbuffer harness. Requirements: `GL_RENDERER` contains `llvmpipe`, exact dimensions and alpha, RGB channel difference at most 2 except at most 0.1% of pixels, exact focus probes, and three consecutive passing runs. The default build has no Mesa dependency. The experiment found a real painter bug (attribute offset), which is the point of running it.

## ARM cross build

The webOS SDK toolchain builds `build/silo` as ELF32 ARM (`arm-webos-linux-gnueabi`, softfp) with CMake + Ninja. Cross success proves the code compiles and links for the target; it proves nothing about runtime behavior.

## Device gates

### Evidence runner

`tools/tv_run.py` drives a TV run and classifies it. It records immutable run identity, hashes the executable actually run (through the IPK's packaged ELF) and the staged fixture, captures raw `/state` snapshots with host monotonic time, preserves first-failure evidence, freezes terminal measurements, and emits distinct machine-readable outcomes (`ok`, `missing-file`, `codec-mismatch`, `codec-unverified`, `zero-frame-timeout`, `rejected-feed`, `run-id-changed`, `crash`, `timeout`, `rejected-criteria`, `post-terminal-failure`, ...). Anything but `ok` exits non-zero.

### Fast on-TV loop

For interactive work, a desktop HTTP server feeds the TV over the LAN: the TV downloads the fixture into the app directory, the app is relaunched, and `/state` is polled. This avoids repackaging the IPK for every media change. It is a development convenience, never evidence by itself.

## What each layer can and cannot prove

| Layer | Proves | Cannot prove |
|---|---|---|
| Host unit tests | Logic, layout, queues, schemas, HTTP routing | GPU output, panel behavior, real codec decode |
| ASan/Valgrind | Memory and lifetime defects on exercised paths | Hardware behavior |
| Software goldens | Deterministic paint/layout output | GLES driver behavior |
| Mesa llvmpipe | Real GLES API usage and coordinate/attribute correctness | Device GPU or panel |
| ARM build | Compilation/link for target | Runtime, ABI, firmware |
| `/state` counters | Pipeline acceptance, callback PTS, bookkeeping | Audible output, panel DV mode, FEL contribution |
| GLES screenshot | The composited GLES layer | The Starfish video plane |

A TV pass requires device evidence plus panel observation, recorded separately from host results.

## Recording evidence

Progress goes in `progress.md` with commit IDs; durable audit memos live in `docs/superpowers/audits/`. A device claim records the build commit, fixture hash, TV model/firmware, exact commands and the observed counters or panel result. Historical device success belongs to the revision that produced it.

## Invariants

- Never claim a TV pass from host evidence.
- Never bless an unreviewed golden.
- Never suppress a sanitizer finding.
- Required fixtures are mandatory; an unavailable fixture is an explicit skip, not a silent pass.

## Related pages

- [Native Shell Architecture](../architecture/native-shell.md)
- [Debug API](../interfaces/debug-api.md)
- [Known Limitations](../status/known-limitations.md)
