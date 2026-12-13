---
type: interface
title: Debug API
description: The gated local HTTP debug interface of Silo - flag/token activation, ports and binding, the /state snapshot schema including the element tree and player JSON, /screenshot generation semantics and status codes, /input key routing and error codes, and the headless host entry point.
tags: [debug-api, http, observability, testing, webos]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-eccbcac2ff6d1f093a5d021e
    resource: repo://src/platform/debug_server.cpp
  - id: openwiki-source-da8d771490784b9cd135492d
    resource: repo://src/platform/debug_server.hpp
  - id: openwiki-source-0e66e881ef4d1619765f3da6
    resource: repo://src/platform/headless_shell.cpp
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Debug API

## Purpose and scope

The debug API is the native replacement for the web app's CDP workflow. It exposes what is on screen (elements, text, rects, focus), a PNG of the current frame, and synthetic remote input. It is deliberately minimal: no command execution endpoint exists.

## Activation and binding

The listener is inert unless both a flag file and a non-empty token file are present (`enabled = flag exists && token non-empty`, fail closed). `debugapi.lan` is an additional opt-in: the server binds `0.0.0.0` only when the LAN flag is set *and* a token exists; otherwise it binds loopback. No environment variable substitutes for the files.

| Setting | Value |
|---|---|
| Device port | `9999` (9998 is taken on the TV) |
| Host default | `1997` |
| Override | `SILO_DEBUG_PORT` (host `--headless`); `0` = ephemeral |
| Files | `debugapi.enabled`, `debugapi.token`, `debugapi.lan` in the app dir |
| Host file dir | `SILO_DEBUG_DIR`, default current directory |

Every request must carry `Authorization: Bearer <token>` or `X-Debug-Token: <token>`. Authentication runs before routing, so a bad token returns **401** for all endpoints.

## GET /state

Returns a JSON snapshot built on the frame-owned thread and published immutably; HTTP workers never read live player containers.

```json
{
  "route": "shell",
  "focusedElement": "shell-one",
  "elements": [
    {"type":"container","id":"shell-root","text":"",
     "rect":{"x":0,"y":0,"w":1920,"h":1080},"visible":true,"parentId":null},
    {"type":"button","id":"shell-one","text":"One",
     "rect":{"x":88,"y":144,"w":192,"h":72},"visible":true,"parentId":"shell-row-a"}
  ],
  "player": {"schemaVersion":1},
  "log": ["debugapi listening port 9999 (LAN)"],
  "state": "shell",
  "width": 1920,
  "height": 1080,
  "frames": 42,
  "presentErrors": 0
}
```

- `elements` is preorder. `parentId` is `null` for the root, so the flat array is reconstructible as a tree.
- `rect` is the logical rect; focus animation never changes it. `visible` is effective visibility (ancestor + local + clip intersection).
- `focusedElement` is the empty string when nothing is usable.
- `player` is an object string: pipeline counters plus diagnostics. Unavailable facts are `null`, never guessed (for example audio presentation is not copied from the video clock, and flat `playing` is not promoted to a per-stream fact).
- `log` holds at most the 50 most recent lines, oldest first.

## GET /screenshot

Returns `image/png` of the current frame, read back on the EGL-owning thread from the already-rendered back buffer (before swap). Encoding happens outside render/swap timing.

- Each request gets a generation; a waiter accepts only its own generation, so a superseded or timed-out request can never receive another request's pixels.
- The frame thread must service the capture within **2 s**; otherwise the endpoint returns **503**.
- A failed render or readback returns **503**.
- On stop, pending generations are cancelled and waiters are notified.

## POST /input

Body: `{"key":"up|down|left|right|enter|back|longpress"}`.

| Result | Status | Body |
|---|---|---|
| Accepted (queued) | 200 | `{"ok":true,"key":"right"}` |
| Malformed JSON / unsupported key | 400 | `{"error":"bad key"}` |
| No handler or bounded queue full | 503 | `{"error":"input not accepted"}` |
| Missing/bad token | 401 | `{"error":"bad token"}` |

Acceptance means *queued*, not executed; the next frame publication makes the effect observable. A successful request logs `input: right`. The same semantic handler serves the physical remote through the Wayland keyboard listener, so HTTP and evdev input cannot diverge.

## Player schema (v1)

The typed player snapshot groups run identity, session facts, clock, per-stream video/audio state, pipeline counters and timing histograms. Media timestamps are signed nanoseconds; wall-clock measurements are milliseconds from `steady_clock`. Values that cannot be observed are `null`. Pipeline-level `BUFFERLOW` is not attributed to a stream unless the firmware identifies it.

## Headless entry point

`silo --headless` starts the same `ShellRuntime` and debug server on the host with no GPU or TV. It reads gate files from `SILO_DEBUG_DIR` (default cwd), uses port 1997 unless `SILO_DEBUG_PORT` is set, publishes a valid snapshot before the listener starts, and exits when the server stops.

## Invariants and failure behavior

- No state or screenshot read generates an input event.
- A screenshot is generation-isolated; no stale frame can be delivered.
- Input overflow is refused with 503, never silently dropped; accepted keys stay FIFO.
- The listener never starts without a token.

## Verification

`tests/unit/test_debugapi_gating.cpp` covers flag/LAN/auth gating, 401 on every endpoint, malformed input 400, stop/drain behavior, screenshot generation isolation, and concurrent `/state` polling during publication. `tests/unit/test_shell_debug.cpp` covers the full shell tree projection, player fields, log truncation, HTTP/physical key equivalence, OK timing, and the 64-slot bound.

## Related pages

- [Native Shell Architecture](../architecture/native-shell.md)
- [Focus Rules](../concepts/focus-rules.md)
- [Testing and Qualification Rig](../testing/test-rig.md)
