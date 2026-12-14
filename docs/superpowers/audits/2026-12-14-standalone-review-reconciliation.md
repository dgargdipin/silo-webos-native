# Reconciliation: Astra's standalone review vs current HEAD

Astra reviewed `32a788d` (standalone, whole-project, 545 lines). This compares
each finding with the tree as it stands at `41b5f3c` plus today's merges, because
a large part of that review was written before the day's work landed. Verdicts
are from this tree, not from the review's own text.

**Already fixed after `32a788d` (device-verified where noted):**

| Finding | Where it was fixed | Evidence |
|---|---|---|
| H1 audio/subtitle unreachable in production | `bfda3f6` (choosers wired to session, HUD and /state), `736b950` (subtitle canvas), font path in `main.cpp` | **On the TV**: audio switch `state: applied` with `active: 2`; subtitles `visible: true` with cue bounds and `rect`, ASS styling (yellow `\an8` top cue) |
| H2 device gate passes with no effects | `tools/device_probe.py` rewritten today: reads `ui.*`, proves build identity, every check names its observation, and `--self-test` runs the scenarios against a **frozen** target and requires them to fail | self-test: 0 scenarios wrongly passed |
| H3 stop blocks the frame owner and reports the wrong outcome | `1911a17` (attempt-owned async teardown, per-attempt record) | **On the TV**: `command.completed` < 1 ms, `session.stop.completed` 99 ms later, terminal retained |
| H4 post-seek audio passes a stale setup gate | `1911a17` (setup decisions generation-specific) | host tests |
| H5 Back lands on the demo shell | `156550e` (Sources is home; Back shows "Already at home") | host + device |
| H7 long audio tails stall | `1911a17` (lane-local room; tail needs no EndOfInput) | host tests |
| H8 differently-cased scheme corrupts the store | `8122bc0` (normalised comparison) | host tests |

**Still open, in the order I will take them:**

| Finding | Why it matters | Plan |
|---|---|---|
| **H9** nonzero container time origin makes a new movie look watched | MPEG-TS with a start offset reported 301 s at t=0 and passed the watched threshold | normalise one elapsed timeline for position, chapters, resume and cues; test shifted/unshifted pairs; device check the callback contract |
| **H10** resume preroll becomes persistable before PLAYING | a frame before transport evidence can retire a checkpoint | separate landing observation from persistence eligibility |
| **H6** source persistence blocks the UI and misstates durability | post-rename fsync failure leaves the disk ahead of the model and the command result | one worker-owned write path with Rejected/SessionOnly/Applied/DurabilityUncertain through UI *and* HTTP |
| **M6/M7** deployment checks and the QA target | `\| tail` masked failures (now fixed in the batch), and `qa_tests` does not link | keep the fail-closed batch; link the QA target against shared objects |
| **M1/M2/M9/M11/M12/M13/M14/M15/M16** | checkpoint scheduling after a backward seek, resume identity claims, stale subtitle commands after a switch, near-repeat seek, switch/EOS ordering, screenshot flake, rapid-seek semantics, delayed PAUSED, double pending open | one lane each, smallest first |
| **M3/M4/M5/M17** | partially fixed in `1911a17` and `b59e2ff`; needs the remaining publication-order and ownership proofs | covered by the subtitle and worker lanes |
| **M8** MP4 cover art counted as a second video track | a normal MP4 with artwork refuses to play | disposition-based inventory |
| **M10** unknown-duration replay | partially fixed in `8122bc0` (a replay reopens Continue Watching); completion history still needs separating from progress | small follow-up |

The review's own roadmap agrees with the completion plan's ordering: "the device
gate must fail closed, then one film a person can start, control, interrupt,
resume and finish on a named TV". H9/H10 come next because they silently corrupt
the facts the whole product rests on (position, resume, watched).
