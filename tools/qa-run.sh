#!/bin/sh
# Build and run the adversarial QA tests (tests/qa/*.cpp).
#
# These are deliberately outside the default gate: a failing QA test is a
# *finding* to be triaged, not a broken build. Use tools/qa-agent.sh to have
# the QA agent write new ones.
#
#   tools/qa-run.sh                  # build + run every case; non-zero on failure
#   tools/qa-run.sh -tc="qa_smoke*"  # arguments go to the QA binary (doctest),
#                                    # never to ctest: the QA cases are not part
#                                    # of the default gate, so there is no ctest
#                                    # argument to forward.
#
# The exit status is the QA binary's own: a run that swallowed it could not
# certify anything. Full output is kept in $BUILD_LOG and $RUN_LOG.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$REPO"

BUILD_LOG=/tmp/silo-qa-build.log
RUN_LOG=/tmp/silo-qa-run.log

# Reuse the locked/capped host build so QA never competes with the real gate.
# A separate build directory: the QA variant (extra target) must never flip
# the cached configuration of the real gate (build-host).
export SILO_BUILD_DIR=build-qa
export BUILD_ARGS="-DSILO_QA_TESTS=ON ${BUILD_ARGS:-}"
# No ctest arguments: host-build.sh runs the default gate, which must not
# inherit a doctest filter meant for the QA binary.
tools/host-build.sh >"$BUILD_LOG" 2>&1 || {
  echo "qa-run: build failed, see $BUILD_LOG" >&2
  tail -20 "$BUILD_LOG" >&2
  exit 1
}
if [ ! -x "$SILO_BUILD_DIR/qa_tests" ]; then
  echo "qa-run: $SILO_BUILD_DIR/qa_tests was not built (see $BUILD_LOG)" >&2
  exit 1
fi

# The QA binary is container-linked, so execute it inside the same image. The
# full output is kept and the binary's own status is what this script returns.
set +e
docker run --rm -v "$REPO:/src" -w /src silo-tools:m0 \
  sh -c './build-qa/qa_tests "$@"' sh "$@" >"$RUN_LOG" 2>&1
status=$?
set -e
cat "$RUN_LOG"

# A pass here means the cases ran: doctest reports "test cases: N | M passed".
# Every TEST_CASE in tests/qa is expected when no filter was given; a filtered
# run only has to have run something (and failed nothing, per the status).
expected=$(grep -h -c '^TEST_CASE' tests/qa/*.cpp | awk '{ total += $1 } END { print total + 0 }')
ran=$(sed -n 's/.*test cases: \([0-9][0-9]*\).*/\1/p' "$RUN_LOG" | tail -1)
if [ "$status" -ne 0 ]; then
  echo "qa-run: QA binary failed (status $status), see $RUN_LOG" >&2
  exit "$status"
fi
if [ -z "${ran:-}" ] || [ "${ran:-0}" -eq 0 ]; then
  echo "qa-run: no QA cases ran, see $RUN_LOG" >&2
  exit 1
fi
if [ "$#" -eq 0 ] && [ "$ran" -ne "$expected" ]; then
  echo "qa-run: ran $ran of $expected QA cases, see $RUN_LOG" >&2
  exit 1
fi
echo "qa-run: $ran QA case(s) passed"
