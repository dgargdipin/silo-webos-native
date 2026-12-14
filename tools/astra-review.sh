#!/bin/sh
# Periodic Astra review: full-project oversight at a low cadence, on top of
# the per-lane reviews.
#
# Every run feeds Astra ALL previous reviews (docs/superpowers/audits/*.md) so
# it keeps its own history, plus the diff and ledger since the last review,
# and asks for a whole-project verdict: design, structure, performance,
# direction, test quality, and the next waves.
#
#   tools/astra-review.sh            # one review now
#   tools/astra-review-loop.sh       # recurring (default every 4 h)
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$REPO"
mkdir -p /tmp/astra

TIP=$(git rev-parse --short HEAD)
LAST_FILE=/tmp/astra/last-review-commit
if [ -f "$LAST_FILE" ]; then
  BASE=$(cat "$LAST_FILE")
else
  BASE=$(git rev-list --max-parents=0 HEAD | tail -1)
fi
RANGE="${BASE}..HEAD"

REVIEWS=$(ls docs/superpowers/audits/*.md 2>/dev/null | tr '\n' ' ')
COUNT=$(ls docs/superpowers/audits/*-astra-review*.md 2>/dev/null | wc -l | tr -d ' ')
OUT="docs/superpowers/audits/$(date +%Y-%m-%d)-astra-periodic-review-$(printf '%02d' $((COUNT + 1))).md"

# A throwaway worktree keeps the review read-only against the live tree.
REVIEW_WT=/tmp/astra/review-wt
rm -rf "$REVIEW_WT"
git worktree add -q --detach "$REVIEW_WT" HEAD
trap 'git worktree remove --force "$REVIEW_WT" >/dev/null 2>&1 || true' EXIT INT TERM

PROMPT=$(cat <<PROMPT_EOF
You are the architecture authority and long-running technical lead for an
open-source C++ media player for LG webOS (native, direct play, Starfish
BUFFERSTREAM, Apple-TV-style remote UI, Kodi-grade playback fidelity). You
have reviewed this project repeatedly; your own earlier reviews are committed
in the repository and are the starting context for this pass.

READ YOUR HISTORY FIRST - every file in these directories, newest last:
  docs/superpowers/audits/*.md     (all previous reviews and guidance)
  docs/superpowers/plans/*.md
  docs/superpowers/specs/*.md
  progress.md                      (the chronological ledger of every wave)
Then read the code that changed since your last review:
  git log --oneline $RANGE
  git diff $RANGE --stat
  git diff $RANGE

Hard product rules (they are the specification):
- never demote media quality (no DV/HDR metadata stripping, no resolution or
  fps reduction, no lossless->lossy audio substitution);
- never silently fall back to another track, version, source or protocol;
- never report a fact that was not observed (unknown stays explicitly unknown).
Owner scope: playback from Ether (his Go server; contract in docs/ether/api.md)
or plain HTTP/HTTPS links such as TorBox. SMB/USB/DLNA/NFS/WebDAV are out of
scope. The owner is offline; you are the decision authority.

STANDING OWNER REQUESTS to incorporate into your plan (they are requirements,
not suggestions):
- Kodi-parity CHAPTER support: chapter list from the container, current/next
  chapter in the HUD, jump next/previous with the remote, a chapter menu with
  names/timestamps, seeks through the ordinary seek path, and honest handling of
  missing/clamped/duplicate chapters (spec §2.9).
- Direct playback of Ether originals and plain HTTP/HTTPS links remains the only
  content scope (no SMB/USB/DLNA).
- The look must be customisable data, not code (theme tokens, one place, no
  inline colours/spacing in screens), and must feel like Apple TV / the owner's
  Apple Silo reference: dark, large type, one lifted focus, short precise
  motion, 60 fps smooth on a 2-core TV. Judge every UI packet against the
  smoothness budgets in spec §2.10 (frame time, no hot-path allocation, text
  atlases, bounded artwork uploads, no blocking work on the frame thread).
  FreeType is available in the sysroot - hand-drawn bitmap fonts are not an
  acceptable end state.

Deliver, in this order:
1. VERDICT: MERGE OK / CONTINUE (do not merge) / STOP-AND-FIX, one line, then a
   short paragraph on what changed in your judgement since the last review.
2. REGRESSIONS since your last review: anything you previously required that
   has been undone, silently diverged, or claimed in the ledger but absent from
   the tree. Be specific (file:line). This project has already had one false
   "merged" claim; check the ledger against the tree every time.
3. REMAINING DEFECTS ranked P0/P1/P2 with the concrete failure scenario for
   each, in the areas: playback lifecycle and fidelity, media I/O and
   cancellation, state/persistence, commands and observability, UI/UX for a
   remote-only viewer, Ether integration and identity, performance/memory.
4. ARCHITECTURE AND DIRECTION: is the current decomposition still right given
   the Ether-only scope? What should be deleted, merged or simplified? Where is
   the design drifting toward a second implementation of something that
   already exists?
5. PERFORMANCE: concrete risks for a 2-core ARM TV (frame loop, allocation in
   hot paths, blocking calls, queue budgets, texture/artwork memory) and what
   to measure next.
6. TEST STRATEGY: what the current suite would still let through, and the
   specific tests to add (name them). Note that tests/qa/ holds adversarial
   QA tests that are NOT part of the gate; judge them on practicality.
7. NEXT WAVES: exactly three waves, each with packet ids, file ownership,
   acceptance criteria and what must NOT be built.
8. THE SINGLE HIGHEST RISK right now, in one paragraph.

Write like a reviewer who has to sign this off: concrete, skeptical, citing
file:line. Do not modify any file.
PROMPT_EOF
)

echo "astra-review: $RANGE ($(git rev-list --count $RANGE) commits) -> $OUT"
# Astra runs through pi (OpenAI provider, gpt-6.3-astra, high reasoning) with the
# full repo reach it needs: it reads files and runs commands inside the review
# worktree, and never writes to it.
printf '%s' "$PROMPT" > /tmp/astra/review-prompt.md
SILO_REPO="$REVIEW_WT" "$REPO/tools/astra-consult.sh" /tmp/astra/review-prompt.md /tmp/astra/review-raw.md \
  || { echo "astra-review: review failed, see /tmp/astra/review-raw-err.log" >&2; exit 1; }

{
  echo "# Periodic Astra review - $(date -Is)"
  echo
  echo "Reviewed range: \`$RANGE\` ($(git rev-list --count $RANGE) commits), tip \`$TIP\`."
  echo
  cat /tmp/astra/review-raw.md
} > "$OUT"

# Commit ONLY the review document: an unattended pass must never sweep up
# whatever a lane or the coordinator happens to have staged.
git add "$OUT"
git commit -q -m "docs: periodic Astra review ($TIP)" -- "$OUT" || true
echo "$TIP" > "$LAST_FILE"
echo "astra-review: wrote $OUT"
