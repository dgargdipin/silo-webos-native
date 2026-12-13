---
type: architecture
title: Native Shell Architecture
description: Ownership and data flow of the retained widget tree, layout solver, focus controller and animator, shell route, paint model, software and GLES renderers, and the device frame lifecycle including the shell-versus-spike route split.
tags: [ui, architecture, rendering, focus, webos]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-d364d949938a433276255c32
    resource: repo://src/main.cpp
  - id: openwiki-source-0e66e881ef4d1619765f3da6
    resource: repo://src/platform/headless_shell.cpp
  - id: openwiki-source-6724b54c5cc299db384ded98
    resource: repo://src/platform/surface.hpp
  - id: openwiki-source-1fbd54f05991a4293ea303c1
    resource: repo://src/ui/element.hpp
  - id: openwiki-source-c14aab57e8392628e7f4cea3
    resource: repo://src/ui/focus.hpp
  - id: openwiki-source-ee8d9e0aaef88c0e1d5d981f
    resource: repo://src/ui/layout.cpp
  - id: openwiki-source-74f3762f49d5806dccae65cd
    resource: repo://src/ui/layout.hpp
  - id: openwiki-source-1a15c3c0b14b480843ba4a7d
    resource: repo://src/ui/paint.hpp
  - id: openwiki-source-2c6aeb069afabd94bc86a0f6
    resource: repo://src/ui/shell_paint.hpp
  - id: openwiki-source-fd25226d3a5837d22576fa69
    resource: repo://src/ui/shell.cpp
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Native Shell Architecture

## Purpose and scope

The native shell is the app-facing UI layer of the webOS port: a deliberately DOM-shaped retained widget tree with deterministic layout and an explicit focus graph. This page describes how the pieces own state and move data, and distinguishes host behavior from device-only (`TARGET_WEBOS`) behavior.

## Ownership model

| Owner | Owns | Never does |
|---|---|---|
| `ui::Element` tree | Styles, children order, stable IDs; solver outputs `rect`, `clip`, effective `visible` | Read wall-clock time or touch the GPU |
| `ui::solveLayout` | Integer geometry for the whole tree | Mutate styles or IDs |
| `ui::FocusController` | The single focused ID | Change layout |
| `ui::FocusAnimator` | Per-ID eased poses over a supplied `FrameTime` | Sample the clock itself |
| `ui::Shell` | One route: tree, focus graph, key semantics, status text | Talk to the platform |
| `platform::Surface` | EGL/GLES context, device frame presentation, capture | Decide focus |
| `platform::ShellRuntime` | Frame-owned input FIFO and snapshot construction | Render |
| `debugapi::Server` | HTTP transport and immutable snapshot publication | Read live player state |

`ui::Element` owns its children in insertion order. IDs are stable across frames and unique within a route; lookup pointers are temporary borrows, never cross-frame references.

## Layout

`solveLayout(root, {width, height})` fills the root to the viewport and lays out each node along its `Flow` (row/column) with padding and gaps. Fixed-axis children keep their pixel size; flexible children share positive remainder equally, with remainder pixels going to earlier children. A negative remainder leaves flexible children at their minima and logical overflow is kept. Effective visibility is ancestor visibility AND local visibility AND a non-empty `rect ∩ clip`; clip is inherited from ancestors and narrowed only when a parent sets `clipChildren`.

## Focus and animation

`FocusGraph` is a declared `landingOrder` plus explicit `Neighbors` per ID. `FocusController` lands on the first usable target (visible, focusable, enabled), protects the current target after any directional input, falls back in declared order when it disappears, and restores a menu invoker when usable. Movement follows explicit edges only; missing, self or absent targets clamp. `FocusAnimator` eases from the currently sampled pose with `1-(1-t)^3` over 120 ms, so reversing mid-transition is continuous.

## Paint and renderers

The paint model is a flat, ordered list of opaque rectangles. `buildPaintCommands` emits visible element backgrounds clipped to each element's clip rect; `buildShellPaint` prepends the full-canvas clear and adds focus-posed button fills, shadows and 5×7 bitmap glyph runs as ordinary rectangles.

Two backends consume the identical list:

- `platform::rasterizeShell` - deterministic host software RGBA8 rasterizer used by the golden harness.
- `platform::GlesShellPainter` - device/Mesa GLES2 batch: six vertices per rect, position plus color attributes, one `glDrawArrays` per frame, blending/depth/dither disabled.

## Frame lifecycle

On device the loop dispatches Wayland events, advances spike work when active, samples `FrameTime` once, steps shell input, paints the selected route once, services a pending screenshot from the rendered back buffer, presents, and finally publishes state. `Surface` therefore splits `renderFrame` (hello or shell paint, no swap), `presentFrame` (swap and present timing) and `captureFramePNG` (readback of the already-rendered frame, shared PNG encoder). Render and swap timings are tracked separately.

## Shell versus spike route

Route is chosen once at startup. A normal launch runs `ShellRuntime`: the key handler enqueues into a 64-slot FIFO, the frame loop drains it and paints the shell. An explicit spike launch (`spike.enabled` + fixture) keeps the legacy hello/spike route with exported video plane, subtitle overlay and the playback harness. The shell route is opaque; the spike route keeps the transparent clear so the exported plane shows through. `route == "shell"` stays stable even when an exported window exists.

## Host behavior

`platform::runHeadlessShell` runs the same `ShellRuntime` and `debugapi::Server` without EGL/Wayland. It publishes a valid snapshot before starting the listener, steps the runtime at one sample per iteration, services capture for that sample, and publishes the result. `silo --headless` is the host entry point; the device binary is cross-built only.

## Invariants and failure behavior

- Exactly one focused ID (or the empty string when nothing is usable).
- Focus animation never changes logical rects.
- A screenshot always belongs to the frame it was rendered from (generation-checked), or returns 503.
- The device shell never paints over the exported video plane on the spike route.

## Verification

Unit tests cover the element tree, exact Home layout rects, overflow/clipping, focus landing/protection/fallback/restoration, HUD traversal fixtures, easing continuity, shell key replay, paint clipping and text runs, and headless debug state/input. Golden tests compare Home rects structurally and three shell frames pixel-exactly; Mesa repeats them on llvmpipe with a bounded tolerance.

## Related pages

- [Focus Rules](../concepts/focus-rules.md)
- [Debug API](../interfaces/debug-api.md)
- [Testing and Qualification Rig](../testing/test-rig.md)
