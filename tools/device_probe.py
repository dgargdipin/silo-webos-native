#!/usr/bin/env python3
"""Device batch runner. Runs ON a host with LAN access to the TV.

    py -3 device_probe.py transport --expect-commit=GIT_SHA
    py -3 device_probe.py --self-test          # proves the gate FAILS when nothing happens
    py -3 device_probe.py transport --base=http://TV:9999 --expect-commit=GIT_SHA

Astra's H2 stands behind every rule here: this is a qualification gate, so it
fails closed. It reads `ui.*` (which is where the app publishes chrome and
chapter state), proves the build identity before measuring anything, and every
check names the observation that would make it pass. A step that observes
nothing is a failure, not a pass - "the state did not change" is never success.
"""
import json
import math
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

BASE = "http://192.168.1.13:9999"
TOKEN = "t6token"
RANGE = "http://192.168.1.16:8768"


class Gate:
    """Checks that must be *observed*; a check with no observation fails."""

    def __init__(self):
        self.passed = []
        self.failed = []
        self.notes = []

    def check(self, name, ok, detail=None):
        (self.passed if ok else self.failed).append(name)
        print(json.dumps({"check": name, "ok": bool(ok), "detail": detail}, sort_keys=True),
              flush=True)

    def note(self, **kw):
        print(json.dumps(kw, sort_keys=True), flush=True)

    def verdict(self):
        self.note(step="verdict", passed=len(self.passed), failed=self.failed)
        return 0 if self.passed and not self.failed else 1


def call(path, method="GET", body=None, timeout=10, base=None, token=TOKEN):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request((base or BASE) + path, data=data, method=method)
    req.add_header("Authorization", "Bearer " + token)
    if data:
        req.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode() or "{}"
        return resp.status, json.loads(raw)


def state(base=None):
    try:
        return call("/state", base=base)[1]
    except Exception as exc:  # noqa: BLE001
        return {"error": str(exc)}


def player(st):
    p = st.get("player") or "{}"
    if isinstance(p, str):
        try:
            p = json.loads(p)
        except json.JSONDecodeError:
            p = {}
    return p


def ui(st):
    u = st.get("ui") or {}
    if isinstance(u, str):
        try:
            u = json.loads(u)
        except json.JSONDecodeError:
            u = {}
    return u


def resume_block(st):
    r = st.get("resume") or {}
    if isinstance(r, str):
        try:
            r = json.loads(r)
        except json.JSONDecodeError:
            r = {}
    return r


def obs(st=None, base=None):
    st = st if st is not None else state(base)
    p = player(st)
    s = p.get("session") or {}
    u = ui(st)
    hud = u.get("hud") or {}
    return {
        "route": st.get("route"),
        "focus": st.get("focusedElement"),
        "hudVisible": hud.get("visible"),
        "hudMenu": hud.get("menu"),
        "chapter": u.get("chapter"),
        "attempt": s.get("attempt"),
        "segment": s.get("segment"),
        "phase": s.get("phase"),
        "requested": s.get("requestedPositionNs"),
        "observed": s.get("observedPositionNs"),
        "landing": s.get("landingNs"),
        "landingTarget": s.get("landingTargetNs"),
        "verified": s.get("positionVerified"),
        "firstFrame": s.get("firstFrameSeen"),
        "playingObserved": s.get("playingObserved"),
        "playingCallbacks": (p.get("pipeline") or {}).get("playingCallbacks"),
        "outcome": s.get("outcome"),
        "cleanup": s.get("cleanup"),
        "error": s.get("error"),
        "offered": resume_block(st).get("offeredPositionNs"),
        "decision": resume_block(st).get("decision"),
        "audio": (p.get("tracks") or {}).get("audio"),
        "subs": p.get("subtitles"),
        "frames": st.get("frames"),
    }


def wait_for(pred, seconds, gate, what, base=None):
    """Poll until `pred` is true. Returns the last observation; `None` after
    the deadline, which the caller turns into a failed check - silence is not
    evidence."""
    end = time.time() + seconds
    last = None
    while time.time() < end:
        last = obs(base=base)
        if pred(last):
            gate.note(step=what, **{k: v for k, v in last.items() if k not in ("subs", "audio")})
            return last
        time.sleep(0.5)
    gate.note(step=what, timed_out=True, **{k: v for k, v in (last or {}).items()
                                            if k not in ("subs", "audio")})
    return None


def leave_playback(gate, base=None, seconds=12):
    """Back through the layers until playback is left.

    Back closes the top-most layer first (track/chapter menu, then the chrome,
    then playback), so a single press is not evidence of leaving. Each step is
    observed; the loop stops when the route is no longer the player.
    """
    end = time.time() + seconds
    while time.time() < end:
        cur = obs(base=base)
        if cur["route"] != "player":
            return cur
        in_menu = (cur["hudMenu"] or "none") != "none"
        key("back", 0.8, base=base)
        after = obs(base=base)
        if after["route"] == "player" and after["hudMenu"] == cur["hudMenu"] and not in_menu \
                and after["hudVisible"] == cur["hudVisible"]:
            # Nothing moved: one more press, then give up and let the caller fail.
            key("back", 0.8, base=base)
    return obs(base=base)


def key(name, wait=0.0, base=None):
    call("/input", "POST", {"key": name}, base=base)
    if wait:
        time.sleep(wait)


def add_source(uri, gate, base=None):
    try:
        status, ack = call("/sources", "POST", {"url": uri}, base=base)
    except urllib.error.HTTPError as exc:
        gate.check("source add accepted", False, {"status": exc.code})
        return False
    cid = ack.get("id")
    settled = None
    if cid:
        for _ in range(50):
            settled = call("/commands/%d" % cid, base=base)[1]
            if settled.get("state") not in (None, "pending"):
                break
            time.sleep(0.2)
    gate.note(step="add", status=status, ack=ack, settled=settled)
    outcome = (settled or {}).get("state")
    # Registered means the app can play it: a durable apply, an explicitly
    # session-only apply (the TV has no durable dir, and the wire says so with
    # durable=false), or a link that was already saved by an earlier run.
    already = "already added" in str((settled or {}).get("error", ""))
    registered = outcome in ("applied", "session-only") or already
    gate.check("the source is registered for this run", registered, settled)
    if outcome == "session-only":
        gate.check("a session-only save is labelled non-durable",
                   (settled or {}).get("durable") is False, settled)
    return registered


def _card_for(name, base=None):
    """The id of the Home or Sources card that names this file, or None."""
    st = state(base)
    for e in st.get("elements") or []:
        eid = str(e.get("id", ""))
        if not (eid.startswith("home-ra-") or eid.startswith("home-cw-") or
                eid.startswith("source-")):
            continue
        if eid == "source-add":
            continue
        if name in str(e.get("text", "")):
            return eid
    return None


def open_focused(gate, base=None, name=None):
    """Open the card that names `name` and play it.

    Home cards reach the Detail screen, and its Play button starts the attempt;
    a Sources row opens directly. Every step asserts the focus it needs, so a
    key that does nothing cannot be mistaken for a successful open.
    """
    target = _card_for(name, base) if name else None
    if target is None:
        # No matching card: fall back to the focused card, but say so.
        gate.note(step="open", fallback=True, focus=obs(base=base)["focus"])
        key("enter", 0.6, base=base)
    else:
        for _ in range(16):
            if obs(base=base)["focus"] == target:
                break
            key("down", 0.3, base=base)
        gate.check("the saved link can be focused on screen",
                   obs(base=base)["focus"] == target, {"wanted": target,
                                                       "focus": obs(base=base)["focus"]})
        key("enter", 0.6, base=base)
    if obs(base=base)["route"] == "detail":
        key("enter", 0.6, base=base)  # Detail -> Play
    opened = wait_for(lambda o: o["route"] == "player" and o["attempt"] is not None, 25, gate,
                      "open", base)
    if opened is not None and name:
        # The gate must prove it opened the file it asked for, not merely that
        # something started: a stale card or a mis-aimed key is a failure.
        titles = [str(e.get("text", "")) for e in state(base).get("elements") or []
                  if str(e.get("id")) in ("player-hud-title", "detail-title")]
        gate.check("the opened item is the requested file",
                   any(name in t for t in titles), {"file": name, "titles": titles})
    return opened


def require_build(gate, base=None, expect_commit=None):
    """A gate that cannot name the build it tested is not a gate."""
    try:
        status, diag = call("/diagnostics?seconds=1", base=base)
    except urllib.error.HTTPError as exc:
        gate.check("diagnostics endpoint reachable", False, {"status": exc.code})
        return None
    build = diag.get("build") or {}
    gate.note(step="build", build=build, recorder=diag.get("recorder", {}).get("capacity"))
    running = build.get("commit")
    commit_pattern = r"(?:[0-9a-f]{7,40}|[0-9a-f]{64})"
    valid = isinstance(running, str) and bool(re.fullmatch(commit_pattern, running))
    gate.check("diagnostics names a Git commit", valid, build)
    clean = build.get("dirty") is False
    gate.check("the running build is clean", clean, {"dirty": build.get("dirty")})
    # Older builds publish a short stamp; a complete stamp is an exact match,
    # never a prefix of a different hash format. Prefer a full manifest SHA.
    matches = (valid and bool(re.fullmatch(commit_pattern, expect_commit or ""))
               and (expect_commit == running or
                    (len(running) < 40 and expect_commit.startswith(running))))
    gate.check("the running build is the expected commit", matches,
               {"running": running, "expected": expect_commit})
    return build if clean and matches else None


def scenario_transport(gate, uri):
    add_source(uri, gate)
    o = open_focused(gate, name=uri.rsplit("/", 1)[-1])
    gate.check("playback starts an attempt", bool(o and o["attempt"] is not None), o)
    playing = wait_for(lambda x: x["phase"] == "playing" and x["firstFrame"] is True, 30, gate,
                       "playing-with-frame")
    gate.check("a frame is presented while playing", bool(playing), playing)
    end = wait_for(lambda x: x["phase"] == "terminal" or x["route"] == "sources", 40, gate, "eos")
    gate.check("the attempt reaches a terminal record", bool(end), end)
    if end:
        gate.check("the terminal outcome is a natural end", end["outcome"] == "naturalEnd", end)
        gate.check("the cleanup result is reported", end["cleanup"] == "succeeded", end)
        gate.check("a verified position was observed", end["verified"] is True and
                   (end["observed"] or -1) > 0, end)
    return gate


def scenario_chapters(gate, uri):
    add_source(uri, gate)
    opened = open_focused(gate, name=uri.rsplit("/", 1)[-1])
    gate.check("the chapter fixture opens", bool(opened and opened["attempt"] is not None), opened)
    wait_for(lambda x: x["phase"] == "playing", 30, gate, "playing")
    key("up", 0.5)  # chrome starts revealed; Up focuses the timeline
    entry = obs()
    gate.check("the chrome is visible before driving it", entry["hudVisible"] is True, entry)
    gate.check("the attempt knows its chapters",
               bool(entry["chapter"]) and (entry["chapter"] or {}).get("count", 0) > 0, entry["chapter"])

    before = obs()
    focus_next = None
    for _ in range(6):
        cur = obs()
        if cur["focus"] == "player-hud-chapter-next":
            focus_next = cur
            break
        key("right", 0.3)
    gate.check("the next-chapter control can take focus", focus_next is not None,
               {"focus": obs()["focus"]})
    if focus_next is None:
        return gate
    key("enter", 0.5)
    landed = wait_for(lambda x: x["phase"] == "playing" and (x["landing"] or 0) > 0, 25, gate,
                      "chapter-landing")
    gate.check("the chapter request lands", bool(landed), landed)
    if landed:
        gate.check("the landing is the requested chapter start",
                   landed["landing"] == landed["landingTarget"] and
                   landed["requested"] == landed["landingTarget"], landed)
        gate.check("the position advanced past the pre-seek value",
                   (landed["observed"] or 0) != (before["observed"] or 0), landed)
        gate.check("the segment advanced for the seek",
                   (landed["segment"] or 0) > (before["segment"] or 0), landed)
        gate.check("the landing is verified", landed["verified"] is True, landed)
    return gate


def scenario_resume(gate, uri):
    add_source(uri, gate)
    open_focused(gate, name=uri.rsplit("/", 1)[-1])
    playing = wait_for(lambda x: x["phase"] == "playing", 30, gate, "playing")
    gate.check("playback runs before the stop", bool(playing), playing)
    time.sleep(12)  # a periodic checkpoint interval, so progress is durable
    before = obs()
    gate.check("verified progress was reached before stopping", (before["observed"] or 0) > 0, before)
    # Back closes the top-most layer first (a track or chapter menu, then the
    # chrome, then playback), so leaving is observed layer by layer rather than
    # assumed from one key press.
    back = leave_playback(gate, seconds=15)
    gate.note(step="back", **{k: v for k, v in back.items() if k not in ("subs", "audio")})
    left = back["route"] != "player"
    gate.check("back leaves playback without waiting for teardown", left, back)
    if back:
        gate.check("the stopped attempt keeps its terminal record",
                   back["outcome"] in ("userStop", "naturalEnd"), back)
    open_focused(gate)
    offer = wait_for(lambda x: x["offered"] is not None, 20, gate, "resume-offer")
    gate.check("reopening offers the committed position", bool(offer), offer)
    if offer:
        gate.check("the offer names a real position",
                   (offer["offered"] or 0) >= (before["observed"] or 0) - 2_000_000_000, offer)
        gate.check("the decision is pending until the viewer answers",
                   offer["decision"] == "pending", offer)
        key("enter", 1.0)
        accepted = wait_for(lambda x: x["decision"] == "resume" and (x["requested"] or 0) > 0, 25,
                            gate, "resume-accepted")
        gate.check("accepting the offer resumes at it", bool(accepted), accepted)
    return gate


def scenario_subs(gate, uri):
    add_source(uri, gate)
    open_focused(gate, name=uri.rsplit("/", 1)[-1])
    wait_for(lambda x: x["phase"] == "playing", 30, gate, "playing")
    key("up", 0.5)
    reached = False
    for _ in range(8):
        if obs()["focus"] == "player-hud-subtitles":
            reached = True
            break
        key("right", 0.3)
    gate.check("the subtitle control can take focus", reached, {"focus": obs()["focus"]})
    if not reached:
        return gate
    key("enter", 0.8)
    key("down", 0.4)
    key("enter", 1.0)
    visible = wait_for(lambda x: (x["subs"] or {}).get("visible") is True, 30, gate, "cue-visible")
    gate.check("a cue becomes visible", bool(visible), visible)
    if visible:
        subs = visible["subs"]
        gate.check("the cue names its interval", subs.get("cueStartNs") is not None and
                   subs.get("cueEndNs") is not None, subs)
        gate.check("the cue has a rectangle on screen", bool(subs.get("rect")), subs)
        gate.check("the selected backend is libass", subs.get("backend") == "ass", subs)
        gate.check("no degradation is reported", subs.get("error") is None and
                   subs.get("degradation") is None, subs)
        cleared = wait_for(lambda x: (x["subs"] or {}).get("visible") is False, 30, gate,
                           "cue-cleared")
        gate.check("the cue clears when its interval ends", bool(cleared), cleared)
    return gate


def scenario_home(gate):
    st = state()
    gate.note(step="home", route=st.get("route"), focus=st.get("focusedElement"))
    gate.check("the app lands on the home route", st.get("route") in ("home", "sources"), st.get("route"))
    keys = {e.get("id") for e in st.get("elements") or []}
    gate.check("the home surface publishes the rails it shows",
               any(k and k.startswith("home-") for k in keys), sorted(k for k in keys if k)[:12])
    key("back", 0.6)
    after = state()
    gate.check("back at home keeps a defined destination",
               after.get("route") in ("home", "sources"), after.get("route"))
    return gate


def fresh_frame_measurement(report, run, since_frame):
    """Use only a wholly fresh rolling window, not boot-lifetime histograms."""
    if (not isinstance(report, dict) or report.get("schemaVersion") != 1 or
            report.get("run") != run):
        return None
    window = report.get("rolling")
    if not isinstance(window, dict):
        return None
    start, end = window.get("startFrame"), window.get("endFrame")
    if type(start) is not int or type(end) is not int or not since_frame < start < end:
        return None
    scenes = {}
    reported_scenes = window.get("scenes")
    if not isinstance(reported_scenes, dict):
        return None
    for name, scene in reported_scenes.items():
        metrics = scene.get("metrics") if isinstance(scene, dict) else None
        interval = metrics.get("frameInterval") if isinstance(metrics, dict) else None
        count = interval.get("count") if isinstance(interval, dict) else None
        if type(count) is not int or count < 2:
            continue
        values = [interval.get(k) for k in ("p50Ms", "p95Ms", "p99Ms", "maxMs")]
        if not all(type(v) in (int, float) and math.isfinite(v) and v >= 0 for v in values):
            continue
        if values != sorted(values):
            continue
        scenes[name] = {
            "frames": scene.get("frames"),
            "frameInterval": interval,
            "overBudgetFrames": scene.get("overBudgetFrames"),
            "droppedSamples": scene.get("droppedSamples"),
        }
    if not scenes:
        return None
    return {"run": run, "startFrame": start, "endFrame": end,
            "budgetMs": report.get("budgetMs"), "scenes": scenes}


def scenario_perf(gate, *, timeout=15, base=None):
    first = (player(state(base)).get("frameBudget") or {})
    run, since_frame = first.get("run"), first.get("endFrame")
    valid = isinstance(run, str) and bool(run) and type(since_frame) is int
    gate.check("the running app exposes a named frame-budget run", valid,
               {"run": run, "endFrame": since_frame})
    if not valid:
        return gate
    path = "/frame-budget?" + urllib.parse.urlencode({"run": run})
    deadline = time.monotonic() + timeout
    last = {}
    while time.monotonic() < deadline:
        try:
            status, last = call(path, base=base)
        except (OSError, ValueError) as exc:
            gate.check("the matching frame-budget run is readable", False, str(exc))
            return gate
        reported_run = last.get("run") if isinstance(last, dict) else None
        if status != 200 or reported_run != run:
            gate.check("the matching frame-budget run is readable", False,
                       {"status": status, "run": reported_run})
            return gate
        measured = fresh_frame_measurement(last, run, since_frame)
        if measured is not None:
            gate.check("fresh scene frame-interval samples were observed", True, measured)
            gate.note(step="interpretation", scope="frame interval, not key-to-photon latency",
                      thresholdEnforced=False)
            return gate
        time.sleep(0.25)
    gate.check("fresh scene frame-interval samples were observed", False,
               {"run": run, "baselineFrame": since_frame, "lastFrame": last.get("endFrame")})
    return gate


SCENARIOS = {
    "transport": scenario_transport,
    "chapters": scenario_chapters,
    "resume": scenario_resume,
    "subs": scenario_subs,
    "home": scenario_home,
    "perf": scenario_perf,
}


def frozen_self_test():
    """Prove the gate fails when nothing happens.

    Astra reproduced the old probe returning exit 0 against a frozen player. This
    serves one immutable, mid-playback /state and asserts that every scenario
    that needs an effect FAILS.
    """
    import threading
    from http.server import BaseHTTPRequestHandler, HTTPServer

    frozen = {
        "route": "player",
        "focusedElement": "player-hud-play",
        "frames": 100,
        "elements": [{"id": "player-hud-play", "type": "button", "text": "Pause",
                      "rect": {"x": 0, "y": 0, "w": 10, "h": 10}, "visible": True}],
        "ui": {"hud": {"visible": True, "menu": "none"},
               "chapter": {"count": 3, "currentIndex": 0, "requestedIndex": None}},
        "resume": {"identityKnown": True, "offeredPositionNs": 21_000_000_000,
                   "decision": None, "watched": False},
        "player": json.dumps({
            "session": {"attempt": 1, "segment": 1, "phase": "playing",
                        "requestedPositionNs": 0, "observedPositionNs": 21_000_000_000,
                        "landingNs": None, "landingTargetNs": None, "positionVerified": True,
                        "firstFrameSeen": True, "playingObserved": True, "outcome": None,
                        "cleanup": "notRequired", "error": None},
            "pipeline": {"playingCallbacks": 1},
            "tracks": {"audio": {"requested": None, "active": 1, "state": "idle"}},
            "subtitles": {"selected": None, "backend": "none", "visible": False,
                          "rect": None, "cueStartNs": None, "error": None},
        }),
    }

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def _send(self, obj):
            body = json.dumps(obj).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path.startswith("/state"):
                return self._send(frozen)
            if self.path.startswith("/diagnostics"):
                return self._send({"build": {"commit": "frozen"}, "recorder": {"capacity": 1},
                                   "events": [], "samples": []})
            if self.path.startswith("/commands/"):
                # The command was applied; the state still never moves.
                return self._send({"id": 1, "state": "applied"})
            self.send_response(404)
            self.end_headers()

        def do_POST(self):
            # Every command is admitted and applied and none of them changes
            # anything: exactly the situation the old gate called success.
            return self._send({"queued": True, "id": 1})

    server = HTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:%d" % server.server_port
    failures = 0
    for name in ("transport", "chapters", "resume", "subs"):
        gate = Gate()
        globals()["BASE"] = base
        try:
            SCENARIOS[name](gate, RANGE + "/spike-clear.mkv")
        except Exception as exc:  # noqa: BLE001 - a crash is a failure, not a pass
            gate.check("the scenario survived a frozen target", False, str(exc))
        code = gate.verdict()
        print(json.dumps({"self_test": name, "exit": code}), flush=True)
        failures += (code == 0)
    server.shutdown()
    globals()["BASE"] = "http://192.168.1.13:9999"
    print(json.dumps({"self_test": "summary", "scenarios_that_wrongly_passed": failures}), flush=True)
    return 1 if failures else 0


def main():
    global BASE
    args = [a for a in sys.argv[1:]]
    expected = None
    for a in list(args):
        if a.startswith("--base="):
            BASE = a.split("=", 1)[1]
            args.remove(a)
        elif a.startswith("--expect-commit="):
            expected = a.split("=", 1)[1].lower()
            args.remove(a)
    if "--self-test" in args:
        return frozen_self_test()
    name = args[0] if args else "transport"
    if name not in SCENARIOS:
        print("usage: device_probe.py [%s] --expect-commit=GIT_SHA [--base=URL]"
              " or --self-test" % "|".join(SCENARIOS))
        return 2
    if not re.fullmatch(r"[0-9a-f]{7,40}", expected or ""):
        print("qualification requires --expect-commit=GIT_SHA", file=sys.stderr)
        return 2
    gate = Gate()
    if require_build(gate, expect_commit=expected) is None:
        return gate.verdict()
    if name in ("home", "perf"):
        SCENARIOS[name](gate)
    else:
        SCENARIOS[name](gate, RANGE + "/" + args[1] if len(args) > 1 else RANGE + "/spike-clear.mkv")
    return gate.verdict()


if __name__ == "__main__":
    sys.exit(main())
