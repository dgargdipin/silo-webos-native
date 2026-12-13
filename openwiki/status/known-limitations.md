---
type: status
title: Known Limitations
description: Evidence-backed gaps in Silo's current capabilities - pending TV qualification, unproven USB access, open audio/AAC behavior, unverified Dolby Vision panel mode and FEL contribution, missing media samples, the unbounded non-range HTTP fallback, unimplemented AV1 DV-off stripping, and remaining M2 work - with what evidence each requires.
tags: [status, limitations, qualification, hardware, audio, dolby-vision]
verified:
  - by: openwiki/0.9.0
    at: 2026-12-13T04:30:16.952Z
sources:
  - id: openwiki-source-d364d949938a433276255c32
    resource: repo://src/main.cpp
generated: { by: "pi", at: "2026-12-13T04:30:16.952Z" }
---

# Known Limitations

## Purpose and scope

This page lists what is **not** yet established, so no reader mistakes a host test or a pipeline counter for a hardware pass. It cites the evidence documents rather than restating every measurement. Owner-dependent items are marked *pending owner decision*; they are not bugs.

## Playback and hardware qualification

| Limitation | Status | Evidence needed |
|---|---|---|
| TV qualification of the media matrix | Pending | On-TV runs with `/state` + panel observation |
| Dolby Vision panel mode (did the TV actually enter DV?) | Unverified | Panel confirmation during playback for P5/P7/P8.1/P8.4/P10 |
| P7 FEL contribution (did the enhancement layer change the picture?) | Unverified | EL-sensitive FEL test with panel comparison; P7 dual-layer feed alone only proves acceptance |
| Audible and synchronized audio across the matrix | Partial | Sustained audible output and A/V skew measurement; DTS:X was heard briefly, later DTS/AAC runs were silent |
| Forced-HDR10 fallback for P8.1 | Host-tested only | TV run comparing identical base-layer bytes with DV off (owner-gated as a default) |
| USB storage access from the installed app | Unproven feasibility probe | Read-only probe from the installed process: enumerate, open, size, read, seek, reopen |
| Real VP8 sample | Missing | A VP8 file at realistic resolution; all synthetic VPx fixtures were 320x180 with AAC |

A passing runner establishes only what it measures. GLES screenshots cannot see the Starfish video plane, and Feed acceptance is not decode or presentation.

## Audio and codecs

- **AAC behavior is open.** A 20 s H.264+AAC clip produced no audible audio, while AV1 with E-AC3 and DTS:X produced output; the earlier zero-frame AV1/VP9 failures were traced to declaring AAC audio, and burst feeding fixed the `BUFFERLOW` starvation. The remaining AAC discrepancy and the software AAC transcode path are unresolved.
- **Dolby Vision profile 10 in AV1** plays, but AV1 DV-off (Dolby OBU stripping) is not implemented: the app fails explicitly with `DV-off AV1 Dolby OBU strip not implemented`.
- **P7 DV-off** is refused (`P7 DV-off not verified; use native Dolby Vision`) until the stripped HDR10 base can be verified.

## Network playback

`player::RangeAvio` falls back to downloading the entire response body into memory when a server ignores Range and returns HTTP 200. This is unbounded for movie-sized media and must be replaced with bounded transfers, `206`/`Content-Range` validation, cancellation and URL redaction before arbitrary user URLs are exposed. Ether HTTP media and local files are unaffected by the fallback policy review.

## Software and milestones

- **M2 is not closed.** The device shell route, GLES painter, Mesa experiment and goldens exist; OpenWiki initialization (this page set), the scripted QA rehearsal and the TV-side remote/USB/qualification batch remain.
- **M3 has not started.** There is no standalone source browser, player session, persistence or production Home yet; the current player is a qualification harness driven by spike files.
- The latest Astra review is recorded as *needs work* for the recovery branch's teardown-lifetime edge cases; see the audit trail.

## Owner-dependent items (pending owner decision)

- Product defaults for Dolby Vision fallback and audio conversion.
- Permanent exclusion of a hardware route that cannot be supported.
- Milestone waivers, releases and cutover.

## Verification

Every row above is backed by `docs/superpowers/audits/` documents and `progress.md` phases. When a limitation is closed, update this page with the evidence document and remove the row only after the evidence exists.

## Related pages

- [Direct Play Architecture](../architecture/direct-play.md)
- [Quickstart](../quickstart.md)
- [Testing and Qualification Rig](../testing/test-rig.md)
