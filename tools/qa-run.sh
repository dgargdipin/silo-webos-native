#!/bin/sh
# Build and run the adversarial QA tests (tests/qa/*.cpp).
#
# These are deliberately outside the default gate: a failing QA test is a
# *finding* to be triaged, not a broken build. Use tools/qa-agent.sh to have
# the QA agent write new ones.
#
#   tools/qa-run.sh            # build + run, keep going on failures
#   tools/qa-run.sh -tc="..."  # pass doctest args through
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$REPO"

# Reuse the locked/capped host build so QA never competes with the real gate.
# A separate build directory: the QA variant (extra target) must never flip
# the cached configuration of the real gate (build-host).
export SILO_BUILD_DIR=build-qa
export BUILD_ARGS="-DSILO_QA_TESTS=ON ${BUILD_ARGS:-}"
tools/host-build.sh "$@" >/tmp/silo-qa-build.log 2>&1 || {
  echo "qa-run: build failed, see /tmp/silo-qa-build.log" >&2
  tail -20 /tmp/silo-qa-build.log >&2
  exit 1
}

# host-build.sh runs ctest; run the QA binary on the host afterwards. The
# binary is container-linked, so execute it inside the same image.
docker run --rm -v "$REPO:/src" -w /src silo-tools:m0 \
  sh -c './build-qa/qa_tests "$@" 2>&1 || true' sh "$@"
