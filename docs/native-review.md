# Silo native client review

## Scope and choices

The active target is `silo-webos-native`. The older browser client and the tvOS
screenshots are visual references. The implementation uses Ether's existing
home, detail, image and direct-play APIs. This work does not change the server,
the Apple client, a TV installation or a real viewer's library.

The starting point was commit `c24d864` plus the local QA cases. The native
shell already had a useful foundation in its route history, remote events,
FreeType atlas, prepared media worker and separate video plane. Replacing these
would have lost the playback diagnostics and introduced a second input model.
The main issues were missing artwork end to end, layout that reused control
geometry for posters, and playback decisions that promoted weak evidence into
user-visible claims. The existing software snapshots also missed differences
in native glyph clipping, image compositing and focus.

I used the Silo tvOS Home capture, the Apple parity and TV UX specs under
`docs/superpowers/specs`, the device observations in `progress.md`, the local
QA findings and the actual Ether routes in
`../ether-src/internal/frontends/silo`. Where those differ I kept the existing
remote order and the explicit Detail choice before playback. The first
activation on Continue Watching opens the exact item. Resume then skips a
redundant confirmation once the probe matches.

## Implementation order

1. **Make the problem reproducible.** Run the native routes, layout, font and
   GLES painters under Mesa. Use isolated synthetic state, local HTTP and
   scriptable remote input. Compare empty, populated and long-list screens.
2. **Make browsing legible.** Use a right-weighted hero with scrims, a quiet
   centered root navigation, distinct media artwork, caption and progress
   layers, and a focus ring that survives busy pictures. Allow a partial next
   shelf as a scroll cue. Keep field errors visible. Use a bounded version
   list and restore focus by identity when it scrolls.
3. **Keep network and image work off the frame loop.** Only accept image
   tickets under the configured Ether prefix. Fetch on a cancellable worker,
   validate image dimensions, downsample JPEG and decode RGB, and reuse
   visible images. The decoded cache is capped at 16 MiB and 64 items. Each
   frame schedules up to 24 different visible jobs and uploads at most one
   new texture. These limits exclude transient decode buffers, the GPU copy
   and the text atlas. A late response cannot cross a profile generation.
   Missing or rejected art falls back to local shading. Home key handling
   uses the retained card identity.
4. **Protect the viewing session.** Scope Home and Search history to the
   active viewer, bind exact resumes to the saved cut, validate a redirect
   before handing it grant headers, and separate a seek landing from forward
   progress. Keep pending scrubs, chapters, track selection, rollback and
   subtitle evidence aligned with the visible controls. Preserve the
   distinction between an unknown codec parameter and a TV limitation.
5. **Verify on both platforms.** Run the host suites, exercise the preview,
   cross-build for ARM and inspect the staged IPK. Then qualify the actual
   display and playback stack on the intended TV.

## What to measure next on the TV

| Exercise | Evidence needed before claiming success |
| --- | --- |
| Cold launch, warm return and sustained D-pad repeats | Time to first useful frame, key to visible focus, frame p50/p95/p99, missed swaps, RSS and texture growth with cold and warm caches |
| Home → fifth card → Detail → last version → Back | No clipped labels, unique focus, stable row and item after reordering, no activation of an unseen target |
| Empty library, offline Ether, expired session, account switch | Clear recovery, usable local links, no previous viewer's titles, images, progress or credentials |
| 1080p and 2160p originals, SDR, HDR10, HLG and Dolby Vision by profile | Input dimensions and metadata, actual panel mode and video plane, frame drops, sync and picture integrity on each file |
| High bitrate LAN control versus the same release through the CDN | Compare measured delivery rate, decoder lead, feed rate, retries, refill duration and drops across a seek and a grant rotation |
| Play, pause, skip, scrub, chapter, audio switch and rollback | Measure time to first advancing frame, landing error, language heard, failure reason, return to the same edition |
| Text, styled and bitmap subtitles | Timing and positioning over a seek, palette, clipping, explicit Off, persistence and missing-font behavior |
| Suspend, resume, quit and relaunch | Confirm teardown, persisted position and track choices, no spurious watched marks or background work |

The 1920 × 1080 UI is intentional. Starfish receives the original route width
and height, so a UHD stream can still be submitted at 3840 × 2160. The host
cannot validate hardware decode, panel signalling, Magic Remote behavior,
audio passthrough or webOS memory pressure. Previous device measurements
are useful controls for retesting, not results from this build. Leave raw
Dolby Vision profile 7 behind the existing device qualification switch.

## Known boundaries

- Preview artwork is illustrative. The live preview returns snapshots after
  input and on Refresh. Its frame rate includes software rasterization, GPU
  readback and PNG transfer.
- Artwork currently supports JPEG and PNG tickets. There is no persistent disk
  cache or general-purpose URL fetcher. A Continue Watching item needs matching
  artwork in the active catalogue to replace its fallback.
- The current detail model is oriented around playable editions. Full series
  navigation, profiles, cast and richer editorial pages need separate
  interaction and backend coverage.
- The legacy software shell goldens remain useful for deterministic layout.
  They do not measure photographic fidelity or real device responsiveness.
