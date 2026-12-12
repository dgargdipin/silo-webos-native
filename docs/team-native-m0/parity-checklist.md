# Parity Checklist — Native C++ Port (PM-Owned)

Seeded 2026-12-12 from spec §8 (`docs/superpowers/specs/2026-12-11-native-cpp-port-design.md`).
Owner: PM (spec §7). Dev/QA supply evidence; Lead reviews; owner eyeballs at milestone gates.
Rule: no item checked without recorded evidence; no item silently dropped (spec §7).
**M0 status: every item unchecked.** "M0-relevant" flags infra plumbing only — it never
checks a product item. Checked-off requires the evidence named in the item's milestone.

## §8 Product Parity Items

### Setup & account
- [ ] Setup/sign-in — Target: M3. Evidence: on-TV + headless flow vs mock Ether (§6.4).
- [ ] Destination verification — Target: M3. Evidence: as above.
- [ ] Account restore rules — Target: M3/M5. Evidence: restore-after-repair scenario via debug API.

### Home / Browse / Search
- [ ] Home Skyline — hero-follows-focus (150ms rest + crossfade) — Target: M3.
- [ ] Home — CW short-press play / long-press detail — Target: M3.
- [ ] Home — rails — Target: M3.
- [ ] Home — peek — Target: M3.
- [ ] Browse/Library — Target: M3 (assign explicitly; roadmap shorthand omits it).
- [ ] Search — chips — Target: M3.
- [ ] Search — recents — Target: M3.
- [ ] Search — clear — Target: M3.
- [ ] Search — scope — Target: M3.

### Detail / Series / Versions
- [ ] Detail — full-bleed hero — Target: M3.
- [ ] Detail — badges — Target: M3.
- [ ] Detail — facts/readout — Target: M3.
- [ ] Detail — My Lists toggles truthful — Target: M3.
- [ ] Detail — Resume — Target: M3 (behavior), M4 (player-side resume floor).
- [ ] Series + episode rail — current anchored — Target: M3.
- [ ] Series + episode rail — watched/progress — Target: M3.
- [ ] Series + episode rail — prev-episode traversal — Target: M3.
- [ ] Versions — 9 slots — Target: M3.
- [ ] Versions — est-vs-probed facts — Target: M3.
- [ ] Versions — Compatible/unknown admission — Target: M3.
- [ ] Versions — pick feedback — Target: M3.
- [ ] Versions — slot binding — Target: M3.

### Player & subtitles
- [ ] Player — HUD traversal table — Target: M4. Evidence: on-TV `/input` passes.
- [ ] Player — hidden-HUD seek — Target: M4.
- [ ] Player — scrubber semantics — Target: M4.
- [ ] Player — Audio/Subtitles menus with selected markers — Target: M4.
- [ ] Player — failure cards — Target: M4 (error-card contract M1).
- [ ] Player — progress reporting — Target: M1/M4.
- [ ] Player — resume floor — Target: M4.
- [ ] Player — stop settlement — Target: M4.
- [ ] Player core — demux + pipeline decode, no-restart track switch, seek — Target: M1.
  Evidence: media matrix green on-TV via `/state` cue/track assertions (spec §9 M1).
- [ ] Subtitles — native libass full matrix (SRT/ASS/WebVTT/SSA + image PGS/VobSub), incl. top placement — Target: M1 (core/overlay), M4 (on-TV matrix). Evidence: §6.6 fixtures + real-file spot checks via debug state.

### Diagnostics / Settings / cross-cutting
- [ ] Diagnostics — capability evidence — Target: M3.
- [ ] Diagnostics — HDR probe mode + human-confirm promotion — Target: M3.
- [ ] Diagnostics — recent-calls log — Target: M3.
- [ ] Settings — Target: M3.
- [ ] Artwork sizing/caching behavior — Target: M3 (assign explicitly; cross-cutting).
- [ ] Server identity change handling — Target: M3 (assign explicitly; cross-cutting).
- [ ] Account restore rules (= Setup & account above; listed here because spec §8 names it again) — Target: M3/M5.

## Infra Foundation (not §8 parity — tracked so M0 plumbing is visible, never counted as parity)

- [ ] **M0-relevant** Sysroot probe + chosen SDK/version recorded (plan T1) — evidence: §1 row 2 of pm-framing.
- [ ] **M0-relevant** Pipeline contract 7 answers recorded (plan T2) — evidence: `docs/kodi-reference.md`.
- [ ] **M0-relevant** Host unit harness green (plan T3) — evidence: `ctest` output.
- [ ] **M0-relevant** FFmpeg/libass reproducible cross-build (plan T4) — evidence: timed clean rebuild + arch/link proof.
- [ ] **M0-relevant** Hello frame on TV + screenshot pixel assert (plan T5) — evidence: `tv_assert_frame.py` PASS + owner eyeball.
- [ ] **M0-relevant** Debug API gating/security (plan T6) — evidence: negative tests + TV tunnel routes.
- [ ] **M0-relevant** Leak gate green (plan T7) — evidence: ASan/UBSan/LSan + Valgrind 0 errors.
- [ ] M2 Shell + OpenWiki + headless goldens — Target: M2. (Not M0; listed to prevent silent drop.)
- [ ] M5 hardening: soak, perf budgets set from baseline, 100%-or-waived reconciliation — Target: M5.

## Update Log

- 2026-12-12 — Seeded from spec §8 by PM for M0. All §8 items unchecked; M0-relevant infra flagged, unchecked pending Task 8 gate evidence. See `pm-framing.md` §1–§2.
- 2026-12-12 — Task 8 (M0 gate): every M0-infra item above now has fresh gate evidence
  in `progress.md` "M0 exit record" (probe 0/1 fresh + 2 at T1, contract §§1–7,
  host 10/64, FFmpeg/libass timed full rebuild 163 s, hello-frame on-TV PASS at HEAD,
  gating tests green, leak gate PASS). Per PM framing §2 + Task 8 instruction the
  infra boxes stay **unchecked** pending the owner gate decision to flip them, and
  all §8 product items stay unchecked — M0 proves infra only, zero parity earned.
