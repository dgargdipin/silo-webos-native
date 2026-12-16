#!/usr/bin/env python3
"""Standalone-player QA over the debug API (M3 acceptance rehearsal).

Usage:
  tv_assert_player.py --base-url http://127.0.0.1:1997 --token t6token
                                                          # the TV tunnel (the
                                                          # full flow)
  tv_assert_player.py --binary build-host/silo            # host: source-add
                                                          # path only; the
                                                          # headless shell has
                                                          # no video plane, so
                                                          # the player route is
                                                          # never opened
  tv_assert_player.py --self-test                         # parsing unit tests

Flow asserted end to end, remote and debug API only:
  cold launch -> add a source by URI -> the command settles (applied, or
  session-only when the run explicitly allows it) -> Enter opens it -> /state
  reports the typed v1 player evidence with a fresh attempt id, an unverified
  position stays null -> the attempt reaches Terminal with a resolved cleanup
  -> Back returns to the sources route with the source still listed and the
  terminal record retained -> a second Enter gets a NEW attempt id, so the
  previous attempt's record can never satisfy it.

The evidence consumed here is the typed schema (schemaVersion 1): every fact is
read from player.session/clock/video/audio/pipeline/timing, and a field the
player did not observe is null, never a number that reads as an observation.

Exit 0 only when every assertion passes; every failure prints the observed
/state so a device run explains itself.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

TOKEN = os.environ.get("SILO_DEBUG_TOKEN", "qa-token")

CLEANUP_RESOLVED = ("succeeded", "notRequired", "failed")
CLEANUP_OK = ("succeeded", "notRequired")


# --- typed v1 evidence parsing (pure functions, see --self-test) ------------


def player_of(state):
    """The typed player object out of /state (JSON string or object)."""
    raw = (state or {}).get("player") or "{}"
    if isinstance(raw, str):
        try:
            raw = json.loads(raw)
        except json.JSONDecodeError:
            return {}
    return raw if isinstance(raw, dict) else {}


def session_of(player):
    session = (player or {}).get("session")
    return session if isinstance(session, dict) else {}


def attempt_of(player):
    """The application-allocated attempt id, or None when not published."""
    attempt = session_of(player).get("attempt")
    return attempt if isinstance(attempt, int) and not isinstance(attempt, bool) else None


def position_of(player):
    """The qualified current-segment position: null until it is observed."""
    session = session_of(player)
    if session.get("positionVerified") is not True:
        return None
    position = session.get("positionNs")
    return position if isinstance(position, int) and position >= 0 else None


def position_is_honest(player):
    """A published position must be observed and non-negative, or absent."""
    session = session_of(player)
    position = session.get("positionNs")
    if position is None:
        return True
    return isinstance(position, int) and position >= 0 and session.get("positionVerified") is True


def terminal_resolved(player):
    """The attempt reached Terminal AND its cleanup is no longer pending."""
    session = session_of(player)
    return (session.get("phase") == "terminal"
            and session.get("cleanup") in CLEANUP_RESOLVED)


def cleanup_ok(player):
    return session_of(player).get("cleanup") in CLEANUP_OK


def command_outcome(final, allow_session_only):
    """Accepted state of one settled command, or AssertionError.

    `session-only` is only success when the run explicitly asked for it: a
    mutation that could not be made durable is not a durable success.
    """
    state = (final or {}).get("state")
    if state == "applied":
        return "applied"
    if state == "session-only":
        if allow_session_only:
            return "session-only"
        raise AssertionError("source add is session-only and the run did not allow it")
    raise AssertionError("source add did not settle as applied (state=%r)" % (state,))


def resume_decision_of(state):
    """The resume decision of the current attempt: null, "pending", "resume",
    "startOver" or "cancel". An offer is a request, never a decision."""
    resume = (state or {}).get("resume")
    if not isinstance(resume, dict):
        return None
    decision = resume.get("decision")
    return decision if isinstance(decision, str) else None


def resume_offer_is_honest(state):
    """A pending offer must name a position; identity is reported separately."""
    resume = (state or {}).get("resume")
    if not isinstance(resume, dict):
        return True
    if resume.get("decision") != "pending":
        return True
    position = resume.get("offeredPositionNs")
    return isinstance(position, int) and not isinstance(position, bool) and position >= 0


def font_backend_of(state):
    """Which text backend painted the last frame, or None when unpublished."""
    font = (state or {}).get("font")
    return font.get("backend") if isinstance(font, dict) else None


def attempt_advances(attempt, previous):
    """A newer attempt id is required: a stale record cannot satisfy it."""
    if attempt is None:
        return False
    return previous is None or attempt > previous


# --- debug API -------------------------------------------------------------


class Api:
    def __init__(self, base, token):
        self.base = base.rstrip("/")
        self.token = token

    def _req(self, path, method="GET", body=None):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.base + path, data=data, method=method)
        req.add_header("Authorization", "Bearer " + self.token)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, json.loads(r.read().decode() or "{}")

    def state(self):
        return self._req("/state")[1]

    def key(self, name):
        return self._req("/input", "POST", {"key": name})

    def add_source(self, uri):
        return self._req("/sources", "POST", {"url": uri})

    def remove_source(self, uri):
        return self._req("/sources", "POST", {"remove": uri})

    def command(self, cid):
        return self._req("/commands/%d" % cid)[1]


def wait_for(fn, timeout_s, what):
    deadline = time.time() + timeout_s
    last = None
    while time.time() < deadline:
        last = fn()
        if last:
            return last
        time.sleep(0.1)
    raise AssertionError("timed out waiting for %s (last=%r)" % (what, last))


def settle_command(api, cid, timeout_s=20):
    """Polls one command id to completion; pending is never an outcome."""
    def done():
        final = api.command(cid)
        return final if (final or {}).get("state") not in (None, "pending") else None
    return wait_for(done, timeout_s, "command %d to settle" % cid)


def expect(cond, msg, state=None):
    if not cond:
        if state is not None:
            print(json.dumps(state, indent=2)[:4000], file=sys.stderr)
        raise AssertionError(msg)


def open_and_settle(api, previous_attempt, timeout_s=40):
    """Enters the selected source and returns the attempt id it started.

    A stale attempt is refused here: the published attempt must be newer than
    every attempt this run already inspected.
    """
    api.key("enter")
    answered = [False]
    entered_detail = [False]

    def player_ready():
        # Home lands on rails since the browsing work: a card opens Detail, and
        # Play there starts the attempt. Drive that path rather than assuming a
        # source list row starts playback directly.
        state_now = api.state()
        if str(state_now.get("route", "")) == "detail" and not entered_detail[0]:
            entered_detail[0] = True
            api.key("enter")
        state = api.state()
        if not str(state.get("route", "")).startswith("player"):
            return None
        if resume_decision_of(state) == "pending":
            # The resume offer is a request: answer it with the ordinary Enter
            # key, once, and keep waiting for the attempt to start.
            expect(resume_offer_is_honest(state), "a pending offer names no position", state)
            if not answered[0]:
                answered[0] = True
                api.key("enter")
            return None
        player = player_of(state)
        return (state, player) if attempt_of(player) is not None else None

    state, player = wait_for(player_ready, 25, "the player route with typed evidence")
    attempt = attempt_of(player)
    expect(attempt_advances(attempt, previous_attempt),
           "attempt %r did not advance past %r" % (attempt, previous_attempt), state)
    expect(position_is_honest(player), "position is not an observed non-negative value", state)

    def terminal():
        state = api.state()
        player = player_of(state)
        # The visible route is deliberately not part of this match: production
        # retains the terminal record after it returns to the list, so a short
        # attempt can be terminal (and back on Sources) before this poll runs.
        if not terminal_resolved(player):
            return None
        return (state, player) if attempt_of(player) == attempt else None

    state, player = wait_for(terminal, timeout_s, "terminal evidence with a resolved cleanup")
    session = session_of(player)
    expect(session.get("attempt") == attempt,
           "terminal evidence answers for attempt %r, not %r" % (session.get("attempt"), attempt),
           state)
    expect(session.get("outcome") is not None, "terminal attempt has no outcome", state)
    expect(cleanup_ok(player),
           "teardown was not clean (cleanup=%r, error=%r)"
           % (session.get("cleanup"), session.get("cleanupError")), state)
    expect(position_is_honest(player), "published position is not observed", state)
    if session.get("firstFrameSeen") is not True:
        # No frame was observed: the only honest terminal answer is a failure.
        expect(session.get("outcome") == "failed",
               "no frame was seen but the outcome is %r" % (session.get("outcome"),), state)
        expect(bool(session.get("error")), "failed attempt has no error text", state)
    return attempt


def leave_player(api, timeout_s=25):
    """Returns the state of the list route, leaving the player only if it is
    still the visible route: an attempt that already ended (terminal evidence is
    retained after returning to Sources) must not be sent a Back that would
    navigate the list underneath instead."""
    def on_list():
        state = api.state()
        return state if not str(state.get("route", "")).startswith("player") else None

    if str(api.state().get("route", "")).startswith("player"):
        api.key("back")
    return wait_for(on_list, timeout_s, "return to the list")


def run_flow(api, uri, allow_session_only, require_freetype=False):
    st = api.state()
    expect(st.get("route") in ("sources", "home"), "cold launch is not on a list route", st)
    # Production typography: the packaged face is the backend, and a bitmap
    # fallback must name its reason instead of substituting silently.
    font = st.get("font") if isinstance(st.get("font"), dict) else {}
    expect(font.get("backend") in ("freetype", "bitmap"),
           "font backend is not published", st)
    if require_freetype:
        expect(font.get("backend") == "freetype",
               "the packaged FreeType face did not load (backend=%r reason=%r)"
               % (font.get("backend"), font.get("fallbackReason")), st)
    if font.get("backend") == "bitmap":
        expect(bool(font.get("fallbackReason")), "bitmap fallback names no reason", st)

    # 1. Add a source; admission is not success, and session-only is not
    #    durability unless this run explicitly requested it. The run owns its
    #    own row: a durable store survives restarts, so a second run must not
    #    inherit the first one's link and read "already added" as a failure.
    removed, ack_rm = api.remove_source(uri)
    if ack_rm.get("id"):
        settle_command(api, ack_rm["id"])
    status, ack = api.add_source(uri)
    expect(status == 202 and ack.get("queued"), "source add was not queued", ack)
    final = settle_command(api, ack["id"])
    command_outcome(final, allow_session_only)

    # 2. The saved link is reachable: Home lists it as a card and the list keeps
    #    a row. Open the list from Home rather than assuming where focus is.
    st = api.state()
    ids = [e.get("id") for e in st.get("elements", [])]
    on_home = st.get("route") == "home"
    if on_home:
        # Home lists the link as a Recently Added card; opening it reaches the
        # Detail screen, where Play starts the attempt. Rails are virtualized,
        # so first move focus into the lower Recently Added rail, then walk
        # right until the card naming this link is materialized and focused.
        basename = uri.split("?")[0].split("/")[-1]
        card = None
        for _ in range(40):
            st_now = api.state()
            want = [e.get("id") for e in st_now.get("elements", [])
                    if str(e.get("id", "")).startswith("home-ra-")
                    and basename in str(e.get("text", ""))]
            if want:
                card = want[0]
                if st_now.get("focusedElement") == card:
                    break
            fid = str(st_now.get("focusedElement", ""))
            api.key("right" if fid.startswith("home-ra-") else "down")
        st_now = api.state()
        expect(card is not None, "the added link is not on the home screen", st_now)
        expect(st_now.get("focusedElement") == card,
               "the home card for the added link cannot be focused", st_now)
    else:
        expect("source-0" in ids, "added source row is missing", st)

    # 3. Enter opens it: the typed evidence appears with a fresh attempt id.
    first_attempt = open_and_settle(api, None)

    # 4. The attempt returns to a list that still knows the link: a Sources row,
    #    or the Home card that names it.
    st = leave_player(api)
    ids = [e.get("id") for e in st.get("elements", [])]
    if "source-0" not in ids:
        # Back from playback lands on the screen that started it: the Detail
        # screen for this link, or its Home card.
        detail_title = next((str(e.get("text", "")) for e in st.get("elements", [])
                             if e.get("id") == "detail-title"), "")
        shown = [e.get("id") for e in st.get("elements", [])
                 if str(e.get("id", "")).startswith("home-ra-")
                 and uri.split("?")[0].split("/")[-1] in str(e.get("text", ""))]
        expect(st.get("route") == "detail" and uri.split("?")[0].split("/")[-1] in detail_title
               or bool(shown), "the link disappeared after playback", st)
    # Terminal evidence is retained: the attempt is still answerable, with its
    # cleanup resolved, after the session object is gone.
    player = player_of(st)
    expect(attempt_of(player) == first_attempt,
           "retained evidence answers for attempt %r, not %r"
           % (attempt_of(player), first_attempt), st)
    expect(terminal_resolved(player), "retained evidence lost its terminal cleanup", st)

    # 5. A second Enter must start a NEW attempt, so the retained record above
    #    cannot answer for it.
    second_attempt = open_and_settle(api, first_attempt)
    expect(second_attempt > first_attempt,
           "the second open reused attempt %r" % (second_attempt,))
    leave_player(api)


def self_test():
    """Unit tests for the pure parsing/verdict functions above."""
    typed = {"schemaVersion": 1,
             "session": {"phase": "opening", "outcome": None, "cleanup": "notRequired",
                         "attempt": 4, "positionNs": None, "positionVerified": False}}
    expect(player_of({"player": json.dumps(typed)})["schemaVersion"] == 1,
           "typed player JSON string was not parsed")
    expect(player_of({"player": "not json"}) == {}, "malformed player text must not raise")
    expect(session_of(typed)["phase"] == "opening", "session group missing")
    expect(attempt_of(typed) == 4, "attempt id not read")
    expect(attempt_of({"session": {"attempt": None}}) is None, "null attempt must stay null")

    # Null position: unobserved must stay absent, and a bare 0 with no
    # verification is not an observed position either.
    expect(position_of(typed) is None, "unverified position must be null")
    expect(position_is_honest(typed), "null position is honest")
    observed = {"session": {"positionNs": 1500000000, "positionVerified": True}}
    expect(position_of(observed) == 1500000000, "verified position not read")
    unverified = {"session": {"positionNs": 0, "positionVerified": False}}
    expect(not position_is_honest(unverified), "unverified zero position must fail")

    # Pending is never an outcome; applied and explicitly allowed session-only are.
    expect(command_outcome({"state": "applied"}, False) == "applied", "applied not accepted")
    expect(command_outcome({"state": "session-only"}, True) == "session-only",
           "explicit session-only not accepted")
    for final, allow, why in (({"state": "pending"}, True, "pending"),
                              ({"state": "session-only"}, False, "unrequested session-only"),
                              ({"state": "rejected"}, True, "rejected"),
                              ({}, True, "missing state")):
        try:
            command_outcome(final, allow)
        except AssertionError:
            pass
        else:
            raise AssertionError("%s was accepted as success" % why)

    # Attempt identity: equal or older ids cannot satisfy a newer attempt.
    expect(attempt_advances(5, 4), "a newer attempt must advance")
    expect(attempt_advances(5, None), "the first attempt has no predecessor")
    expect(not attempt_advances(4, 4), "an equal attempt id must be refused")
    expect(not attempt_advances(3, 4), "a stale attempt id must be refused")
    expect(not attempt_advances(None, None), "a missing attempt id must be refused")

    # Resume decisions are nullable, and a pending offer must name a position.
    expect(resume_decision_of({}) is None, "a missing resume group has no decision")
    expect(resume_decision_of({"resume": {"decision": None}}) is None,
           "a null decision must stay null")
    expect(resume_decision_of({"resume": {"decision": "pending"}}) == "pending",
           "a pending decision was not read")
    expect(resume_offer_is_honest({"resume": {"decision": "pending",
                                              "offeredPositionNs": 60000000000}}),
           "an offered position is honest")
    expect(not resume_offer_is_honest({"resume": {"decision": "pending",
                                                  "offeredPositionNs": None}}),
           "a pending offer without a position must fail")
    expect(font_backend_of({"font": {"backend": "freetype"}}) == "freetype",
           "font backend not read")

    # Terminal evidence requires the cleanup to be resolved.
    pending = {"session": {"phase": "terminal", "cleanup": "pending"}}
    expect(not terminal_resolved(pending), "pending cleanup must not be terminal evidence")
    failed = {"session": {"phase": "terminal", "cleanup": "failed"}}
    expect(terminal_resolved(failed) and not cleanup_ok(failed),
           "a failed teardown is resolved evidence but not a clean one")
    done = {"session": {"phase": "terminal", "cleanup": "succeeded"}}
    expect(terminal_resolved(done) and cleanup_ok(done), "clean terminal evidence not accepted")
    print("PLAYER QA SELF-TEST: PASS")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-url", help="existing debug API (TV tunnel)")
    ap.add_argument("--binary", help="host silo binary to launch headless")
    ap.add_argument("--token", default=TOKEN)
    ap.add_argument("--self-test", action="store_true",
                    help="run the parsing unit tests and exit")
    ap.add_argument("--allow-session-only", action="store_true",
                    help="accept a session-only source mutation as success "
                         "(only when the run explicitly expects it)")
    ap.add_argument("--uri", default="http://127.0.0.1:9//qa-fixture.mkv",
                    help="URI to register (default is unroutable on purpose: the "
                         "assertions only require an honest failure, not a picture)")
    args = ap.parse_args()

    if args.self_test:
        self_test()
        return 0

    proc = None
    work = None
    try:
        if args.base_url:
            api = Api(args.base_url, args.token)
        else:
            if not args.binary:
                ap.error("one of --base-url or --binary is required")
            work = tempfile.mkdtemp(prefix="silo-player-qa-")
            for name in ("debugapi.enabled", "debugapi.lan"):
                open(os.path.join(work, name), "w").close()
            with open(os.path.join(work, "debugapi.token"), "w") as f:
                f.write(args.token)
            # The app only writes a durable source list into an existing
            # directory; a missing one makes every mutation session-only.
            state_dir = os.path.join(work, "state")
            os.makedirs(state_dir, exist_ok=True)
            env = dict(os.environ, SILO_DEBUG_DIR=work, SILO_DEBUG_PORT="0",
                       SILO_STATE_DIR=state_dir)
            proc = subprocess.Popen([args.binary, "--headless"], env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            base = None
            for _ in range(200):
                line = proc.stdout.readline().decode(errors="replace")
                if not line:
                    break
                if "listening on port" in line:
                    base = "http://127.0.0.1:" + line.split()[-2]
                    break
            expect(base, "headless shell never reported its port")
            api = Api(base, args.token)
        run_flow(api, args.uri, args.allow_session_only,
                 require_freetype=bool(args.base_url))
        print("PLAYER QA: PASS")
        return 0
    except AssertionError as e:
        print("PLAYER QA: FAIL: %s" % e, file=sys.stderr)
        return 1
    finally:
        if proc:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        if work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
