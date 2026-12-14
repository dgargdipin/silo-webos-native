# Owner rulings - 2026-12-14 (authoritative; supersedes lane defaults)

1. **Parallel range reads: ship Auto, max two in-flight ranges, Single override.**
   Viewer never opts in to a transport optimisation. A good 70 -> 194 -> 162 Mb/s
   result on one route is a reason to try two *there*, not to open two for every
   file. Every attempt starts on one reused connection. Three good windows is a
   safety check, not a speed test.

   Lane 2 may open only when ALL of these hold:
   - Pinned representation from the first accepted media response: finite,
     seekable VOD, known total length, strong ETag, same effective resource and
     representation-selecting request/auth context, identity encoding. No weak
     ETag, no size-only match, no late ETag that blesses bytes already fed.
   - Three consecutive, fully received sequential windows in the current read
     epoch: single-part 206, exact requested Content-Range, exact body length,
     unchanged total, same strong ETag. Probe/metadata reads and retries do not
     count. Send `If-Match` on range requests and validate the response. A
     server that cannot meet the guard stays single. (RFC 9110 15.3.7.3)
   - A reason to probe and room to do it: sustained measurement shows single-lane
     usable goodput below ~1.25x media demand, or contiguous buffered data
     dropping toward the low watermark. Reserve both windows inside the cache
     cap. No speculative second lane during pause, seek, near EOF, or with the
     cache full.
   - Lane 1 gets the earliest missing bytes; lane 2 fetches the next disjoint
     window. Publish only validated, contiguous, current-epoch bytes. Cancel
     both on seek; discard late completions. Keep two only if they improve
     contiguous goodput over comparable intervals while playback needs data
     (15% as a tuning threshold, not a contract). Back off on throttling or lack
     of benefit. An unusable auxiliary response is discarded and the validated
     primary route stays. On identity change or 412, stop and reopen cleanly.
     Never splice a 200 body into a requested offset.
   - Language: never claim "2x faster", "uses 100% of bandwidth", guaranteed
     smooth playback, or "two TCP connections" merely because two range requests
     are active. Without a measured comparable gain say only "Parallel read
     active", and show observed throughput in diagnostics. Redact signed URLs.
   - Test before enabling Auto: wrong offsets, short bodies, ignored ranges,
     changed identity, out-of-order completion, seek with both lanes in flight.

2. **Dolby Vision Profile 7**: ship refusal on the unqualified route, with
   Versions / Back; keep the original route for developer diagnostics. Zero
   dropped frames over LAN proves smooth playback on that run, not that the TV
   rendered the enhancement layer. Defer libdovi pending dependency approval.
   Any later opt-in must be labelled "Convert to Dolby Vision 8.1 (discards
   enhancement layer)", actually convert metadata and update signaling, never
   silently fall back to HDR10, never call the result full Profile 7.

3. **Refill timeout**: at 20 s of involuntary rebuffering end the attempt with
   `REFILL_TIMEOUT` and show Retry / Versions / Back. Keep the last frame only
   if it survives releasing the pipeline. Trickle bytes do not restart the
   timer; Pause, Seek and normal EOF do not count. Retry opens a fresh attempt
   at the last verified position for the same edition. No retry loop, no quality
   downgrade, no watched update.

4. **Cache**: RAM only. ~120 MB is a provisional ceiling, not an allocation or a
   per-lane budget. Count in-flight reservations, out-of-order data and retained
   bytes together; tune against measured peak memory on the TV. No flash spill.

5. **Skip/autoplay**: none. Keep explicit Next chapter, disabled when there is no
   next chapter.

6. **Remembered tracks**: apply only on a unique match for the same profile and
   edition, including explicit subtitle Off. Show one brief non-blocking notice
   after the track is *active*. Missing/ambiguous match: do not guess and do not
   overwrite the saved preference. "DTS 5.1" is a source label, not proof of what
   the receiver got.

7. **Subtitles**: ship Delay, Size, Vertical offset, Background, Reset. Positive
   delay means later. Keep authored ASS by default; allow deliberate style
   overrides for ordinary dialogue where supported; never globally move or resize
   positioned signs, drawings or animations. Disable controls the active renderer
   cannot honour. Reset clears styling/timing overrides, not the track choice.

8. **Chapter vs resume**: the explicitly chosen chapter wins for this attempt.
   Saved resume is untouched until the current seek generation has landed and
   genuinely progressed - an open, seek ack or preroll frame is not enough.

9. **Back**: decide by what is on screen, not by the last key. Dismiss the top
   sheet, then an interactive playback HUD, then leave playback and restore prior
   focus. Passive notices do not consume Back. At Home use the platform exit
   flow rather than trapping Back on "Already at home". Verify native behaviour
   on the TV; LG's back-button guidance is for web apps.

10. **Artwork**: text-first. Only Ether-hosted or Ether-proxied posters, never
    arbitrary URLs from link metadata. Decode off the frame thread, cap decoded
    and GPU memory, defer poster fetches during playback startup or refill.
    Missing art never blocks focus or playback.

11. **Accessibility**: English only for now, strings centralised. Readable
    contrast, focus that does not rely on colour, D-pad navigation as baseline.
    A simple large-text/high-contrast preset outranks artwork polish and does not
    wait for localisation.

12. **Top 10**: omit. Continue Watching / Recently Played from verified local
    history only; local plays are not a catalogue rank.

13. **Ether**: read-only catalogue plus direct-link pilot in the next build.
    Manually added links stay usable if Ether is down. No server playback
    sessions, watch-state writes or silent edition substitution until the exact
    edition is bound through link resolution, range reads and grant renewal.

14. **Profiles**: one active profile in the UI. Scope catalogue cache, track
    preferences, progress and pending writes by stable server/account/profile IDs
    now, with a separate local-only scope. Cancel stale work on scope changes so
    a late result cannot leak across profiles.

15. **Outbound traffic**: configured sources and Ether only, plus explicitly
    trusted media origins where a source requires redirects. No telemetry, update
    checks, poster lookups outside Ether, or unrequested fallback CDN. Recheck
    every hop; never forward credentials across origins or silently downgrade
    HTTPS.

16. **Downgrade**: no data loss is required; old builds understanding new fields
    is not. Keep the supported previous build's link/progress format readable and
    writable; put new-only fields in a separate versioned store if needed.
    Unreadable or newer state must never become a writable empty library. Gate
    release on old -> new -> old -> new, editing links and recording progress at
    every step, checking neither goes missing nor attaches to the wrong edition.
