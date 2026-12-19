# Silo: build and release plan

Scope: standalone native Silo for LG webOS. The feature branch is the product,
not a delta against another branch. Ether is a separate service and should only
change when a tested client requirement cannot be met with its existing API.

## Keep, change, defer

Keep the native C++ app, one remote/navigation model, the GLES renderer, and the
Starfish adapter. The Linux Mesa preview paints the same native shell; a
browser is only its screen/remote. It is not a second frontend. Keep Home as
the start, and retain the compact bar while destinations are few. Use Apple's
editorial hierarchy and predictable remote focus as a quality reference, not
as a mandate to reproduce an Apple implementation or brand.

The native preview at the starting revision has a clear marquee and focus
ring, but the no-art cards are hard to distinguish and Detail reads like a
technical inventory. Prioritize type, rhythm, readable labels, and a single
clear action. Build Detail around Play/Resume, Start Over and Versions. Put
edition specifics in a separately scoped Versions surface with stable focus,
an explicit selection and return to its exact invoker. Remove repeated resume
copy, keep one progress cue, and make empty/offline states useful. Do not
fill the missing editorial art with previews that block remote interaction.

## Order of work

| Slice | Implementation | Gate |
| --- | --- | --- |
| Host loop | Keep surfaceless Mesa preview runnable on a fresh checkout. Exercise a real Home–Detail–Back round trip and retain rendered frames plus route/focus evidence. | Expected title/focus restored, separate empty state, no production state or credentials. |
| Exact choices | Treat Resume, Start Over, chapter start, default Play, Versions and Retry as different intents. Bind a saved-cut action to its selected checkpoint identity, not just a timestamp or locator. Carry intent through grant/open; Back or a new request supersedes all stages. | Same-position A/B test, replaced local source, rotated Ether offer, fresh attempt, and no unintended Start command. |
| Real visible state | Route/revision fences protect queued input but logical adoption is not a successful GPU swap. Publish an interaction snapshot at presentation, drive activation from stable IDs, reject stale or not-yet-presented targets. Move display-settings persistence off the frame owner. | Failed/delayed swap, repeat/queued OK, modal close, and durable-state error tests. |
| Design and interaction | Capture representative no-art, real-art, long-title, Large/contrast, loading and offline cases. Ship Home/Detail/Versions together; test couch distance with a physical D-pad before changing every screen. Add a scripted host Application fixture for HUD, chooser, scrub, captions and recovery rather than calling the shell preview a player. | One input owner and one visible focus; exact row/viewport restored; artwork decode is bounded; no fake Play on unavailable assets. |
| Playback | Keep source identity, decode/feed, pause/seek/landing and persistence as distinct evidence. Use the existing scripted pipeline and local fixtures for deterministic correctness. Rerun any red host regression before relying on an old findings ledger. Keep adaptive transport opt-in/guarded until it wins on comparable real device runs. | Cold start; seek while paused; chapter; exact Resume; track switch with rollback; authored ASS and bitmap captions; rebuffer; EOS; no silent downgrade. |
| Ether integration | Pin both revisions and test disposable server identity/profile, actual catalogue art, explicit/default grants, renewal, blocked/expired grants and changed-item recovery. Don't assume a mock implements the deployed contract. | A trace from visible choice through immutable representation and successful range reads to observed local playback; no HLS or replacement after an exact choice. |
| Ship | Cross-build and stage an identified IPK; qualify on the same LG, firmware and package. Keep a tested rollback package and exercise read/write compatibility across install versions. | Device acceptance below. No host substitute. |

Ether follow-ups identified from the current code, not from the older review:
restoring a saved cut still partly depends on its being represented in the new
offer list. Give saved cuts their own action independent of temporary offer
IDs. Check that a fresh grant cannot replace the validators of a known
immutable representation, and that a reply arriving after Back or a stopped
attempt cannot update durable pins before its owning attempt accepts it.
Test A resolving just as the viewer chooses B, and A renewing just after B
becomes active. For any uncertain outcome, keep the previous checkpoint
unchanged and offer a visible way to select a different edition.

## Device acceptance and evidence

Record source SHA/dirty flag, package digest, runtime build ID, firmware, TV
model, and fixture identity. Pass `--expect-commit=<built SHA>` to
`tools/device_probe.py`; it stops before input on an unknown, dirty or
mismatched build. New builds report the full source revision; older short
stamps remain readable. The source identity alone does not establish uniqueness
of the IPK or running process.
Test SDR, HDR10, HLG and qualified Dolby Vision
profiles individually; leave unqualified P7 behavior explicitly gated. Test
audible audio/AV sync, codec fallback requiring consent, subtitle compositing,
pause/seek, interrupted networking, and next-launch exact Resume. Check that
Developer Mode stays active during a reboot-based test when applicable.

On a measured 60 Hz TV, use 16.7 ms as the frame-period reference, not a claim.
Report UI frame p50/p95/p99, misses, key-to-visible latency and resource high-water
marks with cold/warm art and debug disabled/enabled. Separate those from time to
first advancing frame, dropped frames, measured playable runway and refill
duration. Measure LAN/CDN on the same content interval and build; do not infer
two TCP connections from two range requests. Report actual outcomes rather
than claiming universal codec support or “uses all the bandwidth.”
