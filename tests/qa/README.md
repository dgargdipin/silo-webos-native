# QA adversarial tests (separate from the default gate)

These tests exist to *find defects*, not to prove the code correct. They are
written by a dedicated QA agent that looks for practical failure modes a real
viewer would hit (a stalled TorBox link, a signed URL that expires mid-play,
a commentary track, a seek past the last keyframe, Back during a load, a
token in a log line...).

Rules:

- Every file here is owned by the QA agent; it never edits `src/` or
  `tests/unit/`.
- Built only with `-DSILO_QA_TESTS=ON` (see `tools/qa-run.sh`), never part of
  the default `ctest` gate, so a red QA test cannot block an unrelated merge.
- A test that fails is a *finding*, not a merge blocker: it is recorded in
  `tests/qa/FINDINGS.md` with the scenario, the expected behaviour and the
  observed behaviour.
- A finding is promoted into `tests/unit/` only after Astra confirms it is
  practical and represents a real product risk, and only together with the
  fix. Promotion is done by the owning lane, not by the QA agent.

Current findings: see FINDINGS.md.
