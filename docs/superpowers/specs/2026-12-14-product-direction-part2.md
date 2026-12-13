# Silo on webOS (native) - product direction, part 2

Owner note, 2026-12-14. Part 1 is
`2026-12-13-revised-product-direction.md` and still governs: Ether or a plain
HTTP/HTTPS link is the only source, direct play never demotes quality, and no
unobserved fact may be reported as success.

This part adds the remaining viewer-facing scope needed for the app to be
finished. Nothing here relaxes part 1.

## 1. Track selection (audio and subtitles)

- Both are chosen from the player, not from a settings screen: a track menu that
  opens from the HUD, lists what the file actually carries, marks the current
  one, and is reachable with the remote alone.
- Each row shows what a viewer needs to decide: language (name, not just a
  code), codec and channel layout for audio; language, `forced` and
  `hearing impaired` for subtitles.
- Selection is applied to the running session without reopening the file when
  the pipeline allows it, and with a visible transition when it does not.
- A track the pipeline refuses is refused loudly with the reason, and the
  previously working track continues. No silent fallback to a different track.
- Choices persist per media item (resume-like), so reopening the same movie
  keeps the chosen audio and subtitle track. Never persist a choice that was
  only planned but not accepted by the pipeline.

## 2. Subtitles

- Embedded text subtitles (SRT/ASS/SSA), external files from the same source
  where the protocol allows it, and forced-only extraction.
- ASS/SSA keep their styling: fonts, sizes, colours, outlines, positioning and
  karaoke timing. A plain-text render of an ASS track is not acceptable as the
  end state; it is allowed only as an explicit, visible "plain" fallback when a
  style feature cannot be rendered.
- Bitmap subtitles (PGS/VOBSUB) render as images, not as missing text.
- Subtitle timing follows the player clock, including after seek and during
  pause; no drift over a feature-length file.
- Styling knobs a viewer expects: size, background opacity, vertical position
  offset, delay. Defaults look deliberate, not accidental.

## 3. Resume

- Every session's progress is remembered per media identity (path + size +
  mtime for links; network identity when known) and offered on reopen.
- Resume is offered, never forced: the screen shows "Resume from 41:12" and
  "Start over".
- Near the end, progress retires (watched) instead of resuming into credits.
- A remembered position is a request, not a claim: the UI says "resume from"
  until the player actually lands there, and the resumed position is verified
  against the player clock.

## 4. Typography and visual craft

- The FreeType engine replaces the bitmap font everywhere it currently appears
  in production UI. Baked bitmap glyphs stay only as a fallback if the font
  fails to load, and that fallback is visible in diagnostics.
- One type scale, one spacing scale, one colour/theme token set, defined in a
  single place; screens never hardcode geometry or colours.
- Text is laid out at 1920x1080 with the safe margins from part 1, at the sizes
  the reference screens use: large title, rail title, card metadata, body.
- Craft means: consistent baseline rhythm, no clipped descenders, no uneven
  letter spacing, no blurry upscaled glyphs, ellipsis instead of hard cuts.

## 5. Browsing experience (silo parity)

- Home: Continue Watching, rails built from the Ether catalog and from the
  user's own links, Recently Added, Top 10 style ranked rail where the catalog
  provides a ranking, and an entry point for a direct link.
- Detail screen per item: artwork, title, year, runtime, ratings where the
  catalog has them, synopsis, audio/subtitle summary from the probe, version
  picker, "Play"/"Resume" and a chapter list.
- Version selection: every exact-release option the source offers is listed with
  what distinguishes it (resolution, dynamic range, audio format, size); the
  chosen one is what plays; an unproven release is listed as unavailable with
  the reason, never silently replaced.
- Search: on-screen keyboard driven by the remote, plus the platform keyboard
  (LG) when the device offers it; results appear as you type; recent searches.
- Navigation never traps focus, every screen has a Back target, and the rail
  keeps its focus position when returning.

## 6. Performance budget (unchanged numbers, now measured)

- 60 Hz frame budget: 16.6 ms, with no allocation in the steady-state frame
  path, no blocking I/O, no glyph rasterisation after warm-up, bounded artwork
  uploads (a fixed number per frame), and a HUD/menu that costs a bounded
  number of quads.
- Every budget claim in a review must cite a measurement from this repo's own
  counters or a device run, not an estimate.
