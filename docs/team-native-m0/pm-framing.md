# M0 PM Framing — Toolchain Spike

Date: 2026-12-12
Branch: `feat/native-m0`
Spec: `docs/superpowers/specs/2026-12-11-native-cpp-port-design.md`
Plan: `docs/superpowers/plans/2026-12-11-native-cpp-m0-toolchain.md`
Parity checklist: `docs/team-native-m0/parity-checklist.md` (PM-owned, spec §7/§8)
Status: Framing only — no M0 task is claimed done by this document. No code, no device interaction.

**PM verdict (Codex consult, 2026-12-12):** M0 closes when a clean checkout produces the
native IPK, that IPK displays the expected frame on the target TV, and the M0 test and
security gates pass. M1 additionally needs a usable LG pipeline path and a Lead ruling on
feed mode. Actual gate results are unknown at framing time.

## 1. M0 Done-Definition (mapped to Plan Task 8)

Plan Task 8 Step 1 requires these lines in `progress.md`, each evidenced by a prior task,
and Step 3 requires re-running probe / leak gate / frame assert with **all PASS — any FAIL
keeps M0 open (no silent carry-over)**.

Definitions used at the gate:

- **Done** — reviewer can reproduce or inspect the result for the recorded build.
- **Started** — evidence partial or verification pending; milestone stays open.
- **Waived-with-owner-note** — explicit owner decision in `progress.md` naming the unmet
  criterion, impact, follow-up owner, and milestone. Required to close over any failed
  Task 8 rerun (this amends Task 8's wording only by owner decision, never silently).

| # | Task 8 line (plan) | Owning tasks | Evidence that closes it |
|---|---|---|---|
| 1 | Sysroot chosen + version | T1 | `docs/kodi-reference.md` records SDK source, version, chosen `SYSROOT`; `cmake/webos-aarch64.toolchain.cmake` names the compiler/sysroot actually used. Note parallel Lead work may correct arch wording — gate uses whatever the pinned probe/toolchain records, consistently. |
| 2 | Probe exit codes | T1 | `probe-report.txt` + recorded exits of `bash tools/probe-sysroot.sh "$SYSROOT"`: negative control (empty/`$HOME` sysroot fails) preserved, plus real inventory of `wayland-client.h`, `EGL/egl.h`, `GLES2/gl2.h`, `libplayerAPIs` headers/libs. Codes: `0` all required found, `1` graphics missing, `2` player missing but graphics present (Luna informational). |
| 3 | Pipeline contract — 7 answers status | T2 | `docs/kodi-reference.md`: pinned Kodi commit/date; each of feed mode, clock/sync, seek/flush, no-restart audio switch, video plane vs EGL texture, audio render/passthrough, HDR/DV metadata answered `proven` (file:line), `header-only`, or `unknown → M1 spike` with the exact resolving TV experiment. Spot-check `grep -rn "libplayerAPIs\|CMediaPipelineWebOS" <kodi-clone>/xbmc/platform/webos`. Doc can be *done* while runtime validation is only *started*. |
| 4 | FFmpeg/libass aarch64 builds reproducible (clean rebuild timed) | T4 (consumes T1) | Timed clean `bash tools/build-ffmpeg.sh` from pinned versions/flags/deps; paths for `libavformat.a`/`libavcodec.a`/`libavutil.a`/`libass.a` retained; **member ELF headers + final linked ELF inspected for target arch** (plan's `file …libavformat.a \| grep aarch64` alone only proves the archive container) and link evidence consuming both families. FFmpeg version banner alone is not link proof. |
| 5 | Hello frame — screenshot path | T5+T6 | `appinfo.json`/`package.json`, native IPK `dev.ether.silowebos.native`, package/install/launch output, `ares-log` FFmpeg version lines, authenticated `/screenshot` PNG, passing `python3 tools/tv_assert_frame.py` asserting pixel (960,540) == clear-color constant from `surface.cpp` at 1920×1080, **plus owner panel eyeball** (color + version text). GL readback alone does not prove presentation. |
| 6 | Debug gating tests green | T6 (+T3 harness) | `tests/unit/test_debugapi_gating.cpp` executed cases actually selected/run (verify `ctest -R debugapi` matches real cases — T3 names the target `unit`): default inert; flag without token inert; missing/wrong token → `401` on an enabled listener; valid token → `/state` 200; LAN bind requires second flag. Retained TV tunnel results for `/state`, `/screenshot`, `/input` echo + `/state.log` line; actual bind address + per-boot token checked. |
| 7 | Leak gate green | T7 (+T3/T6 suites) | `ctest --test-dir build-host --output-on-failure` shows smoke+gating cases ran; `tools/run-leak-gate.sh` records planted-leak FAIL then clean exit 0 under ASan/UBSan/LSan and Valgrind `--leak-check=full --error-exitcode=99` → `ERROR SUMMARY: 0 errors`; `tools/valgrind.supp` suppressions each Lead-noted, never silent. |
| 8 | TV webOS version recorded | T5/T8 | Target model + exact webOS version in `progress.md`, with capture source tied to the frame run (plan leaves method unspecified — record it when done). |

Gate hygiene (Codex): Task 8's three reruns alone do not cover the clean dependency
rebuild, citation review, OS-version provenance, or debug-gating results — those live in
retained evidence above. The exit record must also carry Lead post-diff + pre-M1 rulings,
the PM parity update (§2), and bug-ledger follow-ups.

**Exit-2 conflict — resolved for framing, owner confirms at gate:** T1 lets hello-frame
work proceed when probe exits `2` (player libs missing) and blocks M1; T8 says every rerun
must pass. PM ruling: exit `2` is recorded as a *failed pipeline prerequisite* and keeps
M0 open under current wording. A graphics-only M0 closure over exit `2` needs an explicit
owner waiver (above).

Reject as success theater: process-alive ≠ frame; host build ≠ TV build; prebuilt archive
≠ reproducibility; Kodi-on-TV ≠ Silo runtime proof; static `/state` or `/input` echo ≠
product parity.

## 2. Parity-Checklist Ownership (Spec §8)

- **Owner: PM** (spec §7). Dev/QA supply evidence; Lead reviews post-diff; owner gives the
  final on-TV eyeball at milestone gates. No milestone closes with items silently dropped.
- Checklist file: `docs/team-native-m0/parity-checklist.md`, seeded verbatim-in-scope from
  spec §8 (atomic items), plus an infra-foundation section for M0-relevant plumbing.
- **M0 checks zero §8 product parity items.** Every §8 item stays `- [ ]` through M0;
  infra items are flagged "M0-relevant" but also stay unchecked until their Task 1–8
  evidence passes — flagging is not checking. (This satisfies "all unchecked except
  infra-relevant" without falsely closing product items; if the owner prefers infra items
  checked at M0 exit, that flip happens only against §1 evidence, at the gate.)
- Cadence: at each milestone kickoff PM assigns owner + required evidence per in-scope
  item; at exit PM records QA evidence, Lead ruling, owner panel verdict. M1: player-core
  + media-matrix evidence. M2: shell/debug-API/harness infrastructure. M3: screens +
  service behaviors. M4: player chrome + full on-TV subtitle behavior. M5: every item
  reconciled to evidence or an explicit owner waiver. Browse/Library and cross-cutting
  artwork/identity/restore must be assigned explicitly where roadmap shorthand omits them.
- New ideas queue as post-cutover items (spec §10 scope-creep mitigation), not riders.

## 3. Ranked M0 Risks & Mitigations

Likelihoods are PM judgments from spec/plan (Codex consult); impact is vs. M1 architecture.

| Rank | Risk | Why | Mitigation / earliest proof |
|---|---|---|---|
| 1 | **Pipeline feed mode unknown** (medium / critical) | If `libplayerAPIs` accepts only URL/file, M1's demux-feed design inverts (plan Review Focus 1). Kodi-on-this-TV de-risks existence, not the entry point. | T2: trace the pinned-Kodi submission call path with file:line citations. Runtime residue → first bounded M1 feed experiment. Any URL-only finding → NO-GO (§4). |
| 2 | **Sysroot missing proprietary libs / ABI mismatch** (medium-high / critical) | No native toolchain on dev box today; OSE sysroot may lack `libplayerAPIs`; wrong-arch/libc loads on host, dies on TV loader (Review Focus 2, 5). | T1 probe (exit 1 vs 2 distinct) + exact file inventory/SDK provenance; T4 arch assert on members+final ELF; T5 on-TV version-print proves loader path; player-lib load verified in first M1 experiment. |
| 3 | **Clock / video-plane / no-restart-switch semantics** (medium / critical) | Determine whether PTS-clocked libass overlay and restart-free track switch (spec §2 anti-goals) are even expressible. | T2 answers Q2/Q4/Q5 from source; unresolved items become named M1 spikes with experiments written down in T2, not vibes. |
| 4 | **Native packaging/launch rejected; blank panel despite readback** (medium / high) | Dev-mode rejection or presentation failure = hello frame never appears (Review Focus 3); GL readback can pass while panel is blank. | T5: pixel assertion **and** owner eyeball; T6 tunnel proof. Process survival rejected as evidence. |
| 5 | **Cross-build drift** (medium / high) | FFmpeg/libass depend on pinned versions, flags, SDK deps; hand-fixes outside the script silently break reproducibility. | T4: every fix lands in `tools/build-ffmpeg.sh`; timed clean rebuild at T8; pinned versions in script header. |
| 6 | **Debug server exposed** (medium / high) | Shipped binary with LAN-bound or unauthenticated listener = state/screenshot/input hole (Review Focus 4; spec §5.1 inert-by-flag). | T6 negative tests (no-flag, no-token, wrong-token 401, LAN needs 2nd flag) + packaged-binary smoke check; loopback default. |
| 7 | **False-green leak gate** (medium / high) | Skipped cases, inactive LSan, or swallowed exit codes hide findings; spec §2 makes leak debt an anti-goal. | T7 planted-leak must FAIL the gate first; T8 rerun shows executed case names + `ERROR SUMMARY: 0 errors`; suppressions documented-only. |

## 4. M1 Go / No-Go Gates

**Conditional-go authorizes only the named investigation** — M0 closure and M1
implementation stay gated until full GO. All four named gates plus the prerequisites below
must be GO (or owner-waived in writing) before M1 planning assumes its architecture.

| Gate | GO evidence | CONDITIONAL-GO | NO-GO |
|---|---|---|---|
| **Pipeline feed mode** (T2 Q1–Q7) | Pinned-Kodi path demonstrates demuxed elementary-packet submission to the LG API; all 7 contract answers recorded (`proven`/`header-only`/`unknown→spike` + experiment); Lead approves demux-feed design in `progress.md`. | Plausible packet path but header-only/unresolved (e.g. clock, plane, packet-lifetime): work limited to the named TV experiments; designs depending on the unknown held. | URL/file-only → proposed M1 design invalid; a pipeline-managed redesign needs fresh Lead ruling + owner decision. Unresolved clock/plane/restart constraints likewise block the overlay/switch design. |
| **Sysroot libs** (T1) | Probe exit `0`: Wayland/EGL/GLES2 **and** `libplayerAPIs` headers+libs inventoried by exact path; SDK source/version pinned; target ABI of libs matches toolchain; player-lib link/load viability shown (full load proof may be the first bounded M1 experiment, named as such). | Exit `0` artifacts exist but ABI/link/load compatibility unproven: limited to ABI + load verification experiments only. | Exit `1`, or exit `2` (graphics-only spike may continue in M0; M1 implementation NO-GO), or confirmed incompatible/unloadable libs. |
| **Hello-frame proof** (T5/T6) | Native IPK installs+launches on target TV (`dev.ether.silowebos.native`, web app install unbroken); `ares-log` FFmpeg lines; authenticated `/screenshot` center-pixel (960,540) matches constant; **owner sees frame on panel**. | Launch + matching readback exist, panel confirmation pending: limited to presentation/tunnel verification. | Packaging/loader failure, blank panel, pixel mismatch, or host-only evidence. |
| **Leak gate** (T7) | Full M0 host suite (smoke + gating) executed under ASan/UBSan/LSan **and** Valgrind `--leak-check=full`, zero findings, planted-leak failure demonstrated, suppressions documented with Lead notes. Host-behind-shim scope per spec §6 as amended; on-TV leak checks only where toolchain permits, vendor libs excluded. | Runs clean but a tool/coverage result pending: limited to gate repair / isolated experiments. | Any finding; gate passes a planted leak; skipped cases presented as pass; silent suppressions. |

Additional prerequisites (Codex — treat as explicit gates, not paperwork):
packaging/launch proven by the IPK itself; reproducible FFmpeg/libass build (§1 row 4);
debug-API security (§1 row 6 — shipped IPK inert by default, flag+per-boot token, loopback
default, only `/state` `/screenshot` `/input`); platform lifecycle catalogued in M0
(launch params, suspend/resume, native packaging type). M1's media-matrix exit needs live
cue/track assertions in `/state` — full widget-state richness is M2's job.

## 5. Codex PM Consult

- Command (read-only framing; prompt fed via stdin heredoc, output via `-o`):
  `codex exec --dangerously-bypass-approvals-and-sandbox -m gpt-6.2-sol -c model_reasoning_effort='"xhigh"'`
  with instructions: no edits, no tests/builds/probes, no device interaction.
- Date: 2026-12-12. Model: `gpt-6.2-sol`, reasoning `xhigh`. Exit 0.
- Raw output saved: `docs/team-native-m0/codex-pm-consult-raw.md` (committed with this file).
- Consult summary: verdict above; M0 acceptance mapped per Task 8 line (§1); exit-2
  conflict flagged; `file libavformat.a` and `ctest -R debugapi` weaknesses flagged;
  GO/CONDITIONAL/NO-GO per gate (§4); 7 ranked risks (§3); zero §8 items checkable in M0
  (§2); success-theater list (§1). PM adopted its framing wholesale; nothing in it was
  contradicted by spec/plan on re-read.
- Recorded in `progress.md` (2026-12-12, one line).
- Caveat: Codex was instructed read-only and the saved raw file is its last message;
  parallel sibling work in the tree (Lead review / kodi-reference) is **not** this
  consult's output and is not claimed or committed by this PM task.

## 6. Evidence & Handoff Notes

- This framing creates no gate evidence itself. M0 remains open until §1 rows pass at the
  Task 8 gate with reruns green (probe, leak gate, frame assert).
- Scope guard for M0: demux/decode/overlay/seek/switch/HDR-DV are M1; widget/focus
  engine, goldens, OpenWiki are M2; screens M3; player chrome M4; soak/perf budgets M5.
  M0 "progress" on any of those is scope creep, not acceleration.
- Next: Dev executes plan Tasks 1–7; Lead consult pre-M1 (plan Task 8 Step 2); PM updates
  `parity-checklist.md` + `progress.md` at the gate. Owner confirms the exit-2 ruling and
  gives the panel eyeball.
