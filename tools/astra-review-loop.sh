#!/bin/sh
# Recurring whole-project Astra review. Default cadence is 4 h: the per-lane
# work stays fast, the project-level oversight stays slow and deliberate.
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
