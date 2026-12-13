#!/bin/sh
# Recurring QA pass: one bounded agent run every QA_INTERVAL seconds
# (default 3600). Runs at low CPU priority, one pass at a time, and logs to
# /tmp/silo-qa/. Stop it with: pkill -f qa-agent-loop.sh
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
INTERVAL=${QA_INTERVAL:-3600}
mkdir -p /tmp/silo-qa
echo "$$" > /tmp/silo-qa/loop.pid
while :; do
  nice -n 10 "$REPO/tools/qa-agent.sh" >>/tmp/silo-qa/loop.log 2>&1 || \
    echo "qa-agent: pass failed ($(date -Is))" >>/tmp/silo-qa/loop.log
  sleep "$INTERVAL"
done
