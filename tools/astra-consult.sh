#!/bin/sh
# Ask Astra (gpt-6.3-astra, high reasoning) about this repo - through pi, with
# the same reach codex had: it reads files and runs commands itself.
#
#   tools/astra-consult.sh <prompt-file> [output-file]
#
# Astra is the project's decision authority. Its rulings are committed under
# docs/superpowers/audits/ so lanes can cite them. The model id is registered in
# pi's catalogue (gpt-6.3-astra) because the catalogue pi ships is older than
# the API; without that entry pi warns "model not found" and sends it as a
# custom id, which still reaches the API but cannot be verified from here.
set -eu
# SILO_REPO lets the periodic reviewer run against its own checkout.
REPO=${SILO_REPO:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}
PROMPT_FILE=${1:?usage: astra-consult.sh <prompt-file> [output-file]}
OUT=${2:-/tmp/astra/consult-out.md}
MODEL=${ASTRA_MODEL:-gpt-6.3-astra}
mkdir -p "$(dirname "$OUT")"
cd "$REPO"
# Full tools on purpose: a reviewer that cannot read the tree cannot review it.
pi --provider openai --model "${MODEL}:high" --no-session --print \
   "$(cat "$PROMPT_FILE")

Repository: $REPO
HEAD: $(git rev-parse --short HEAD)
You have full read access (and may run commands); cite file:line. Do not modify
files unless the prompt explicitly asks for a patch." 2>"${OUT%.md}-err.log" | tee "$OUT" >/dev/null
grep -q . "$OUT" || { echo "astra-consult: empty reply, see ${OUT%.md}-err.log" >&2; exit 1; }
echo "astra-consult: wrote $OUT ($(wc -c <"$OUT") bytes)"
