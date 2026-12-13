---
type: concept
title: Focus Rules
description: The remote-first focus model of the native shell - usable targets, declared landing order, directional protection, ordered fallback, explicit neighbor edges with clamping, menu invoker restoration, eased focus animation, OK hold classification and focus-loss reset.
tags: [focus, input, remote, ui, interaction]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-0f0dbd5b28e0b576a3257d0b
    resource: repo://src/platform/remote_input.cpp
  - id: openwiki-source-5b99f664c6feed08c4d44f9f
    resource: repo://src/platform/remote_input.hpp
  - id: openwiki-source-a3ba18dc5c7215e90640307b
    resource: repo://src/ui/focus.cpp
  - id: openwiki-source-c14aab57e8392628e7f4cea3
    resource: repo://src/ui/focus.hpp
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Focus Rules

## Purpose and scope

Focus is the primary interaction model: every normal workflow must be achievable with D-pad, OK and Back. These rules are implemented in `ui::FocusController`, `ui::FocusAnimator` and `platform::RemoteInput`, and are exercised as table-driven fixtures - including a HUD traversal table that is test scaffolding, not product chrome.

## Usable targets

A target is usable only when it resolves in the current tree, is effectively visible, is focusable and is enabled. Hidden, clipped, removed and disabled targets are never landed on.

## Landing and recovery

`FocusGraph::landingOrder` is the declared priority order.

- With no current target, focus lands on the first usable ID.
- Before any directional input, a newly usable earlier shelf takes focus (the "first usable shelf" rule).
- After any arrow - including a clamped one - the current ID is protected while it remains usable.
- If the current ID disappears, focus falls back to the first usable landing ID, or to the empty string when nothing is usable.
- Reconcile is idempotent and runs in declared order.

## Movement and clamping

Movement follows **explicit neighbor edges only** (`Neighbors{up,down,left,right}` per ID). There is no geometry inference. A missing edge, an edge naming an absent ID, a self edge, or a target that is not usable all clamp: focus does not move. A clamped direction is not an error and does not clear the protected target.

## Menu restoration

Explicit restoration (`restore`) prefers the invoker ID when it is usable; otherwise it uses the same ordered landing fallback. This is the rule for returning from a menu or overlay to the control that opened it.

## Animation

Focus animation is transform-only and never changes logical rects. Poses are sampled from the current value with:

```text
t = clamp(elapsed / 120ms, 0, 1)
eased = 1 - (1 - t)^3
pose = lerp(from, to, eased)
```

Endpoints are neutral `(scale 1, lift 0, shadow 0)` and focused `(1.06, 8, 8)`. At the midpoint the lift is 7 px. Retargeting samples the current pose first, so reversing mid-transition is continuous on both the incoming and outgoing targets; settled neutral transitions are discarded.

## OK hold classification

`RemoteInput` normalizes evdev codes into semantic keys:

- Arrows and Back act on key-down.
- OK/Enter is classified on key-up: a hold of **500 ms or more** is `LongPress`, otherwise `Enter`.
- A duplicate OK down while already held produces no action; exactly one action follows a completed hold.
- `reset()` clears the hold tracker on keyboard enter/leave or removal, so a release after focus loss cannot activate anything.

Unknown codes produce no action.

## Invariants and failure behavior

- At most one focused target; empty string means none.
- Focus never lands on an unusable target.
- Focus animation cannot alter layout.
- A stale OK release after focus loss is swallowed.
- Input is bounded (64-slot FIFO on the shell runtime); overflow is refused, never dropped silently.

## HUD traversal fixture

The HUD table is supplied as explicit edges in tests and asserted to follow: Play Right→Scrubber; Play Down→Audio (or Scrubber when no track buttons); Scrubber Left/Right→self; Scrubber Up→Play; Scrubber Down→Audio; Subtitles/Track traversal per the fixture; and clamped `Play ↔ Audio ↔ Subtitles`. The test variants supply their own graph edges so each rule is checked independently.

## Verification

`tests/unit/test_ui_focus.cpp` covers landing/fallback/protection, invoker restoration, HUD variants, absent/self/missing edges, easing endpoints, midpoint and reversal continuity. `tests/unit/test_shell_debug.cpp` covers OK timing (499 ms Enter, 500 ms LongPress), duplicate downs, reset during a hold, and HTTP/physical input equivalence.

## Related pages

- [Native Shell Architecture](../architecture/native-shell.md)
- [Debug API](../interfaces/debug-api.md)
