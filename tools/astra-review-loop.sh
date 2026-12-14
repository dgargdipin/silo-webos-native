#!/bin/sh
# Recurring whole-project Astra review.
#
# OFF BY DEFAULT (owner ruling, 2026-12-14): a review costs real money, so the
# project does NOT run one on a timer. Reviews are deliberate events now:
#   tools/astra-review.sh            # one whole-project review, on demand
# and one final in-depth review before release. This loop exists for the case
# where a long unattended stretch genuinely needs a timer; ask the owner first.
#   REVIEW_INTERVAL=14400 tools/astra-review-loop.sh
# Stop with: pkill -f astra-review-loop.sh
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
INTERVAL=${REVIEW_INTERVAL:-14400}
mkdir -p /tmp/astra
echo "$$" > /tmp/astra/review-loop.pid
while :; do
  nice -n 10 "$REPO/tools/astra-review.sh" >>/tmp/astra/review-loop.log 2>&1 || \
    echo "astra-review: pass failed ($(date -Is))" >>/tmp/astra/review-loop.log
  sleep "$INTERVAL"
done
