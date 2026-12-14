## Ruling 1 — Audio switching

**Choose (b). Always reload the pipeline for audio changes on this firmware.**

The observed terminal `STR_ERROR` disqualifies the in-place path from production on this device. It does not establish which individual operation caused the error, but it establishes that the complete transaction is unsafe.

Do not attempt an in-place switch first. Keep that mechanism available for separate qualification on other firmware.

### Required transaction

1. Validate the requested track through `planPlaybackRoute`. Refuse unsupported selections before disturbing playback.
2. Snapshot the previous working route, verified presentation position, pause state and subtitle selection.
3. Publish `pending` with an immutable request identity. Show **Switching audio…**.
4. Retire the existing pipeline and its queued packets. Establish a fresh pipeline generation and producer identity.
5. Prepare the explicitly requested audio stream and Load with its codec and `audioOptJson`, preserving video and HDR configuration. Resume at the captured position without another resume prompt.
6. Commit `applied` only after all of the following hold:
   - Matching producer preparation acknowledgement.
   - Successful new pipeline load.
   - Accepted target-stream audio with a valid timestamp inside the existing `SwitchReprimeWindow` of ±500 ms.
   - Fresh, verified video presentation within the existing landing tolerance.
7. Restore the viewer's transport and subtitle state. A paused switch may remain pending until playback resumes and supplies the required evidence.

The reload is an internal playback transition. It must not produce a user-stop outcome, retire a checkpoint, or navigate to Sources.

### Failure invariant

**Every settled switch has exactly one of three outcomes.**

| Outcome | Required evidence |
|---|---|
| `applied` | Requested route proven working. |
| `refused` | Previous route retained or successfully restored and proven working. Viewer informed. |
| `failed` | Neither route can be established. Explicit terminal playback error. |

If the target reload fails, attempt **one bounded restoration** of the previous route at the captured position using a fresh pipeline. Apply the same proof requirements to restoration.

If restoration fails too, publish `active: null`, retain both failure reasons, preserve the last verified checkpoint and surface the terminal error. Never report the old route as active merely because it was active before switching.

### Acceptance checks

- [ ] `dual-audio.mkv` switches **440 → 880 → 440 Hz**, confirmed audibly on the TV.
- [ ] Each change records the reload mechanism, new generation, target stream, accepted target packet and verified landing.
- [ ] No `changeAudioCodec` call occurs on this firmware's production path.
- [ ] Playback continues near the captured position, with no resume dialog or unintended restart at zero.
- [ ] Switching while paused preserves pause.
- [ ] Injected target Load, prepare, asynchronous pipeline and timeout failures restore the original working route and display a refusal.
- [ ] Injected restoration failure produces the explicit terminal outcome above.
- [ ] Stale callbacks, queued old audio, missing timestamps and a second overlapping request cannot satisfy or overwrite the first transaction.

This qualifies **reload-based switching**. The restart-free switching requirement remains unproven.

## Ruling 2 — Subtitle fonts and rendering evidence

**Approve (a), (b) and (c), with one important implementation detail.**

### A. Supply the bundled font explicitly

The production implementation already contains most of the required machinery.

- `src/player/subtitle_service.cpp` reads `defaultFontPath` and registers the font.
- `src/player/subtitle_compositor.cpp` calls `ass_add_font` and configures `ASS_FONTPROVIDER_NONE`.
- `src/media/player_session.cpp` forwards `SessionConfig::subtitleFontPath`.

The missing connection is in `src/main.cpp`, where the production session configuration is constructed. Wire the resolved packaged font path through there.

```cpp
sessionConfig.subtitleFontPath =
    fontLoaded ? textEngine.fontPath() : appDir + "/DejaVuSans.ttf";
```

Use `DejaVu Sans` as the default family. Register bundled and attached fonts before configuring lookup. Keep fontconfig disabled and font loading on the subtitle worker.

### B. Make `renderSerial` truthful

**Advance `renderSerial` once per successfully composed, nonempty visible frame belonging to the current subtitle identity.**

| Condition | `visible` | Cue bounds | `renderSerial` |
|---|---|---|---|
| No active cue | `false` | `null` | Unchanged |
| Active cue with visible pixels | `true` | Actual cue interval | Advance |
| Missing font or failed composition | `false` | `null` | Unchanged |
| Paused, unchanged composition | Preserved | Preserved | Unchanged |
| Seek, Off or invalidation | `false` | `null` | Unchanged |

Require actual nontransparent pixels after clipping. A decoded cue or a non-null libass image list alone is insufficient.

Keep overlay clearing independent of the render counter. The existing `readySerial` mechanism can deliver an invisible frame even when `renderSerial` stays unchanged.

Also prevent texture reuse across subtitle identities. Either maintain a monotonic render serial across compositor reopenings or include the subtitle identity in the GPU upload-cache key.

### C. Surface missing-font degradation

A selected text track with no usable font must publish `error: "no_font"` and display a viewer-facing message such as **Subtitles unavailable — required font could not be loaded.**

Keep A/V playing. Retain the requested selection for diagnosis. Clear the error when subtitles are disabled or a working selection replaces it. Bitmap tracks must remain independent of text-font availability.

### Acceptance checks

I verified the committed fixture streams and packet timings with FFprobe.

| Fixture | Presentation interval | Required visible text |
|---|---:|---|
| `long-mixed.mkv` — SubRip, stream 3 | 2–6 s | `TOP CUE scene two` |
| `long-mixed.mkv` | 30–34 s | `BOTTOM CUE thirty` |
| `spike-subs.mkv` — ASS, stream 2 | 0.5–2.5 s | `BOTTOMCUE first line` |
| `spike-subs.mkv` | 3–5.5 s | `TOPCUE second line` |

- [ ] Confirm the actual words on the TV, including the authored ASS top/bottom positioning. Capture photographic or video evidence alongside `/state`.
- [ ] During a visible cue, require correct bounds, nonempty rectangle, advancing render evidence and `error: null`.
- [ ] Between cues, require null bounds, `visible: false`, stable serial and a physically clear overlay.
- [ ] Pause during a cue, seek across it, disable subtitles and re-enable them. Verify no stale pixels survive.
- [ ] Enable subtitles after producer read-ahead and verify the next due cue is still delivered. The existing QA finding F035 makes this a separate acceptance requirement.
- [ ] Inject an unavailable font with no alternative face. Verify visible degradation, stable render serial and uninterrupted A/V.

**Final evidence boundary:** accepted audio packets establish pipeline acceptance. Composed subtitle pixels establish rendering. Device qualification additionally requires the viewer to hear the intended track and see the intended words.

These are implementation rulings based on your device observations and source inspection at `bfda3f6`. I have not independently rerun the TV scenarios.
