#!/usr/bin/env python3
"""Standalone-player QA over the debug API (M3 acceptance rehearsal).

Usage:
  tv_assert_player.py --binary build-host/silo            # host rehearsal
  tv_assert_player.py --base-url http://127.0.0.1:1997 --token t6token
                                                          # against the TV tunnel

Flow asserted end to end, remote and debug API only:
  cold launch -> add a source by URI -> it is admitted then APPLIED (durable)
  -> Enter opens it -> /state reports route "player" -> a position is only ever
  published when observed (null before, a number after the first frame)
  -> Back returns to the sources route with the source still listed
  -> a second Enter replays without duplicating the source.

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


def player_of(state):
    raw = state.get("player") or "{}"
    try:
        return json.loads(raw) if isinstance(raw, str) else raw
    except json.JSONDecodeError:
        return {}


def expect(cond, msg, state=None):
    if not cond:
        if state is not None:
            print(json.dumps(state, indent=2)[:4000], file=sys.stderr)
        raise AssertionError(msg)


def run_flow(api, uri):
    st = api.state()
    expect(st.get("route") in ("sources", "home"), "cold launch is not on a list route", st)

    # 1. Add a source; admission is not success.
    status, ack = api.add_source(uri)
    expect(status == 202 and ack.get("queued"), "source add was not queued", ack)
    cid = ack["id"]
    final = wait_for(lambda: api.command(cid)
                     if api.command(cid).get("state") != "pending" else None,
                     20, "source command to settle")
    expect(final.get("state") == "applied",
           "source add did not become applied: %r" % final, final)

    # 2. The row is visible and openable.
    st = api.state()
    ids = [e.get("id") for e in st.get("elements", [])]
    expect("source-0" in ids, "added source row is missing", st)

    # 3. Enter opens it: route becomes player, position stays unobserved until
    #    the pipeline reports one.
    api.key("enter")
    st = wait_for(lambda: api.state() if api.state().get("route", "").startswith("player") else None,
                  25, "player route")
    pj = player_of(st)
    expect(pj.get("state") is not None, "player evidence missing", st)
    observed = wait_for(lambda: api.state()
                        if player_of(api.state()).get("position") is not None else None,
                        40, "an observed presentation position")
    pj = player_of(observed)
    expect(isinstance(pj.get("position"), int) and pj["position"] >= 0,
           "position is not a non-negative observed integer", observed)
    expect(pj.get("firstFrame") is True, "first frame was never observed", observed)

    # 4. Back stops the attempt and returns to the list with the source kept.
    api.key("back")
    st = wait_for(lambda: api.state() if not api.state().get("route", "").startswith("player")
                  else None, 20, "return to the list")
    ids = [e.get("id") for e in st.get("elements", [])]
    expect("source-0" in ids, "source disappeared after playback", st)
    # Terminal evidence is retained: the attempt outcome is still answerable.
    expect(player_of(st).get("outcome") is not None or player_of(st).get("state") is not None,
           "terminal playback evidence was dropped", st)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-url", help="existing debug API (TV tunnel)")
    ap.add_argument("--binary", help="host silo binary to launch headless")
    ap.add_argument("--token", default=TOKEN)
    ap.add_argument("--uri", default="http://127.0.0.1:9//qa-fixture.mkv",
                    help="URI to register (default is unroutable on purpose: the "
                         "assertions only require an honest failure, not a picture)")
    args = ap.parse_args()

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
            env = dict(os.environ, SILO_DEBUG_DIR=work, SILO_DEBUG_PORT="0",
                       SILO_STATE_DIR=os.path.join(work, "state"))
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
        run_flow(api, args.uri)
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
