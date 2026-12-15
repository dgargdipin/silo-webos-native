# Astra implementation rulings (two-lane Auto, refill timer, ASS overrides, downgrade, exit)

## 2. Two-lane Auto: one renewal owner, two separate keys
- Renewal is single-flight on `(attempt, oldGrantGeneration)`.
- Every range completion is checked against
  `(attempt, seekEpoch, grantGeneration, requestedRange)`.
- On renewal: stop dispatching old-generation reads, cancel or fence both lanes,
  preserve only previously validated committed bytes.
- Validate the new URL with `If-Match` at the current first missing byte before
  publishing the candidate grant.
- A seek during renewal keeps the same renewal operation but redoes the range
  probe for the new seek. Resume on ONE lane and requalify; ignore stale
  callbacks including stale 403/412. A current-generation identity mismatch is
  terminal, never a reason to splice another source.
- v1 tuning:
  - Open: three clean sequential windows + two eligible 2-second single-lane
    samples; probe only if usable goodput < 1.25x estimated forward demand or
    contiguous runway is falling toward low water; require real read demand and
    room for both ranges in the shared cap.
  - Keep: after two comparable 2-second dual-lane samples, keep two only at
    >=15% more contiguous validated goodput, no worse wait on the earliest
    missing bytes, no added rebuffer. Never count speculative out-of-order bytes
    or time paused/seeking/renewing/cache-full. Incomparable samples: park lane 2
    without recording win or loss.
  - Back off: park lane 2 on pressure, auxiliary errors or throttling; honour
    Retry-After without extending playback's deadline. A completed probe that
    misses the keep bar locks the attempt to one lane in v1; a token rotation
    does not reopen it.

## 4. Refill timer
Renewal never buys time. One monotonic 20-second deadline per involuntary
rebuffer episode. Renewed token, good headers, out-of-order data or a trickle of
bytes does NOT reset it. Recovery = crossing the resume watermark and returning
to advancing playback on the current generation; no fresh clock because the UI
toggled states. At deadline: stop and show Retry / Versions / Back. A definitive
expired/revoked grant or source change may terminate sooner with its own reason.
Test: renewal completing at 19.9 s with no playable bytes must still time out.

## 3. ASS overrides: decide per event, not per style
Dialogue and a sign can share one style. Start with a conservative allowlist of
plain, default-positioned dialogue. Protect events with \pos, \move, \org,
\clip/\iclip, drawing mode \p/\pbo, transforms \t, karaoke/fades, explicit
alignment or event margins, or anything not confidently classified. For eligible
events: scale font size, adjust vertical margin in script coordinates, apply
background only when explicitly requested. Never overwrite shared style records,
alignment or drawing geometry. Authored and adjusted events stay in one render
pass so layer order/collision survive. libass's hard-override detector is
narrower than this policy. If the pinned library cannot do that in one pass, ship
Delay/Reset for authored ASS and leave Size/Offset/Background off for ASS until
it can. Adjust plain text now. Test a sign and dialogue sharing one style, on
screen together, with and without overrides.

## 5. Downgrade: split
Leave the prior build's links/progress paths and write format intact. Track
preferences live in a versioned store keyed by stable server/account/profile and
exact edition. Ether catalogue is a separately discardable cache. Live focus,
notices, publication and attempt generations stay in RAM. Persist notice
deduplication separately only if it must survive restart. Old-build edits/deletes
win over stale sidecar data; never resurrect a deleted link, never treat an
unreadable store as empty. Test old->new->old->new with real IPKs, edits and
progress writes at each step, plus corrupt sidecar and interrupted write.

## 6. Exit: one idempotent PlatformClose
Breaking the frame loop is the LAST step, not the close path. Home Exit
confirmation, platform Close and fatal display loss converge on one idempotent
PlatformClose. Background/suspend is different. Stop accepting input and jobs;
fence late callbacks; request media/network Stop and persist only the last
verified checkpoint. Wait within bounds on owning threads, not from a platform
callback. Stop rendering and release the media binding before destroying its
surface. Release GL objects while the context is current, unbind/destroy owned
EGL resources, destroy dependent Wayland objects and queues, best-effort flush
without spinning, then disconnect. If a worker still owns a resource at the
deadline, do not free it underneath that worker: record incomplete cleanup and
use the bounded terminal-exit policy.
