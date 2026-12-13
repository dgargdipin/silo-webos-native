#!/bin/sh
# Background QA agent: looks for practical defects a viewer would hit, and
# records them as adversarial tests under tests/qa/ plus FINDINGS.md entries.
#
#   tools/qa-agent.sh            # one pass
#   tools/qa-agent-loop.sh       # repeat forever (see that script)
#
# The agent may ONLY touch tests/qa/. It never fixes src/ and never edits
# tests/unit; a finding is promoted to the real gate only after Astra agrees
# it is practical and the owning lane lands the fix together with the test.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
# QA writes into its own long-lived worktree so it never dirties the
# integration tree. Fall back to the main tree when it is absent.
QA_REPO=${QA_REPO:-/home/dgargdipin/repos/qa-wt}
[ -d "$QA_REPO/.git" ] || QA_REPO="$REPO"
cd "$QA_REPO"
mkdir -p /tmp/silo-qa

BRANCH=$(git rev-parse --abbrev-ref HEAD)
TIP=$(git rev-parse --short HEAD)

PROMPT=$(cat <<'PROMPT_EOF'
You are a QA engineer trying to break an open-source C++ media player for LG
webOS (native, direct play, Starfish BUFFERSTREAM). Your job is to find
PRACTICAL defects a real viewer would hit - not style issues, not theoretical
purity. Think like the owner: he plays an original file from Ether or pastes
a TorBox/HTTP link, sits down to watch, and uses a remote.

Read first: tests/qa/README.md, tests/qa/FINDINGS.md, docs/superpowers/audits/
(especially the latest Astra review), progress.md, and the source you test.

Hard product rules you may treat as the specification:
- Never demote media quality (no DV/HDR metadata stripping, no resolution or
  fps reduction, no lossless->lossy audio substitution).
- Never silently fall back to another track, version or source.
- Never report a fact that was not observed (unknown must stay explicit).

Write adversarial tests in tests/qa/ ONLY (new files named qa_<topic>.cpp,
doctest). Build and run them with tools/qa-run.sh. A test that FAILS is a
finding: keep it (marked with a docstring comment explaining the viewer
scenario) and record it in tests/qa/FINDINGS.md using the format that file
documents, with the observed output as evidence.

Rules:
- Touch no file outside tests/qa/. Never edit src/, tests/unit/, CMakeLists.txt,
  docs/ or progress.md.
- One pass = at most 6 new tests, each targeting a DIFFERENT failure mode.
- Prefer tests that need no network and no device: fixtures in tests/fixtures,
  loopback servers via httplib (already vendored), injected fakes for the
  pipeline/adapter, and pure logic (URL entry, redaction, resume maths,
  scheduling, error classification).
- If an existing QA test no longer compiles because the code moved on, either
  fix the test or delete it and note why in FINDINGS.md.
- Do not duplicate an existing finding; extend it instead.

Finish by appending a short "Pass <timestamp> (<commit>)" line to FINDINGS.md
listing what you added and the pass/fail count from the run.
PROMPT_EOF
)

echo "qa-agent: pass on $BRANCH@$TIP ($(date -Is))"
# QA writes into its own long-lived worktree so it never dirties the
# integration tree. Fall back to the main tree when it is absent.
QA_REPO=${QA_REPO:-/home/dgargdipin/repos/qa-wt}
[ -d "$QA_REPO/.git" ] || QA_REPO="$REPO"

codex exec -m gpt-6.3-astra -c model_reasoning_effort="high" \
  --dangerously-bypass-approvals-and-sandbox \
  --cd "$QA_REPO" \
  "$PROMPT" 2>&1 | tee /tmp/silo-qa/pass-$(date +%s).log
