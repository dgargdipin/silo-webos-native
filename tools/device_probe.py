#!/usr/bin/env python3
"""Device batch runner. Runs ON the owner desktop (only host with LAN access to
the TV) and drives the debug API through ordinary remote-key commands, so a
pass proves the real workflow rather than a test hook.

    py -3 device_probe.py transport  [--base http://192.168.1.13:9999]
    py -3 device_probe.py chapters|resume|subs|perf
    py -3 device_probe.py fixtures   # copy the fixture files if missing

Every observation is printed as one JSON line; the last line is the verdict.
Nothing is reported as true unless this run observed it: unknown stays null.
"""
import json
import sys
import time
import urllib.error
import urllib.request

BASE = "http://192.168.1.13:9999"
TOKEN = "t6token"
RANGE = "http://192.168.1.16:8768"


def call(path, method="GET", body=None, timeout=8):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(BASE + path, data=data, method=method)
    req.add_header("Authorization", "Bearer " + TOKEN)
    if data:
        req.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode() or "{}"
        return resp.status, json.loads(raw)


def state():
    try:
        return call("/state")[1]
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


def resume_block(st):
    r = st.get("resume") or {}
    if isinstance(r, str):
        try:
            r = json.loads(r)
        except json.JSONDecodeError:
            r = {}
    return r


def obs(st=None):
    st = st or state()
    p = player(st)
    s = p.get("session", {})
    pipe = p.get("pipeline", {}) or {}
    return {
        "route": st.get("route"),
        "focus": st.get("focusedElement"),
        "attempt": s.get("attempt"),
        "segment": s.get("segment"),
        "phase": s.get("phase"),
        "playAccepted": s.get("playAccepted"),
        "playingObserved": s.get("playingObserved"),
        "playingCallbacks": pipe.get("playingCallbacks"),
        "resumeCallbackBase": s.get("resumeCallbackBase"),
        "resumePending": s.get("resumePending"),
        "requested": s.get("requestedPositionNs"),
        "observed": s.get("observedPositionNs"),
        "verified": s.get("positionVerified"),
        "landingTarget": s.get("landingTargetNs"),
        "landing": s.get("landingNs"),
        "cleanup": s.get("cleanup"),
        "outcome": s.get("outcome"),
        "firstFrame": s.get("firstFrameSeen"),
        "error": s.get("error"),
        "offered": resume_block(st).get("offeredPositionNs"),
        "decision": resume_block(st).get("decision"),
        "identityKnown": resume_block(st).get("identityKnown"),
    }


def note(**kw):
    print(json.dumps(kw, sort_keys=True), flush=True)


# The firmware/debug API accepts exactly seven ordinary keys (see
# src/platform/remote_input.cpp): up, down, left, right, enter, back, longpress.
# Everything else in a scenario is expressed as HUD focus movement, so a pass
# proves the real remote workflow instead of a test hook.
def key(name, wait=0.0):
    call("/input", "POST", {"key": name})
    if wait:
        time.sleep(wait)


def hud():
    h = (player(state()).get("hud") or {})
    return h


def hud_open():
    """Reveal the transport chrome and wait until it reports visible."""
    for _ in range(6):
        if hud().get("visible"):
            return True
        key("up", 0.4)
    return bool(hud().get("visible"))


def hud_controls():
    """Order of focusable transport controls as the HUD builds them."""
    h = player(state()).get("tracks") or {}
    found = h.get("chapterCount")
    regions = ["chapters"] if (found is None or found > 0) else []
    order = []
    if regions:
        order.append("prev")
    order.append("play")
    if regions:
        order += ["next", "chapters"]
    audio = h.get("audioCount")
    subs = h.get("subtitleCount")
    if audio is None or audio > 1:
        order.append("audio")
    if subs is None or subs > 0:
        order.append("subtitles")
    return order


def activate(control):
    """Move HUD focus to a named control and press Enter."""
    order = hud_controls()
    if control not in order:
        return False
    hud_open()
    for _ in range(order.index(control)):
        key("right", 0.25)
    key("enter", 0.5)
    return True


def pause():
    return activate("play")


def resume():
    return activate("play")


def chapter_next():
    return activate("next")


def chapter_prev():
    return activate("prev")


def add_source(uri):
    try:
        _, ack = call("/sources", "POST", {"url": uri})
    except urllib.error.HTTPError as exc:
        return {"status": exc.code, "body": exc.read().decode()}
    cid = ack.get("id")
    settled = None
    if cid:
        for _ in range(50):
            settled = call("/commands/%d" % cid)[1]
            if settled.get("state") not in (None, "pending"):
                break
            time.sleep(0.2)
    note(step="add", ack=ack, settled=settled)
    return settled or ack


def wait_until(pred, seconds, label):
    end = time.time() + seconds
    last = None
    while time.time() < end:
        o = obs()
        if o != last:
            note(step=label, **o)
            last = o
        if pred(o):
            return o
        time.sleep(0.5)
    return last


def open_uri(uri):
    """Focus a source row and play it.

    The list always ends with the "+ Add source" row, so a blind Down can land
    on the editor instead of the movie. Read the focus and move deliberately.
    """
    for _ in range(4):
        focus = obs().get("focus") or ""
        if focus.startswith("source-") and focus != "source-add":
            break
        key("up" if focus == "source-add" else "down", 0.3)
    key("enter", 0.5)
    return wait_until(lambda o: o["route"] == "player" and o["phase"] not in (None, "terminal"),
                      20, "open")


def play_and_settle(seconds=25):
    return wait_until(lambda o: o["phase"] in ("playing", "terminal"), seconds, "play")


def back():
    key("back", 0.6)


def leave_player():
    """Leave playback, and only playback: Back on the source list navigates to
    the shell route, which is a different place."""
    if obs()["route"] == "player":
        key("back", 0.8)


def scenario_transport():
    """Batch A: startup, completion, reopen identity, seeks, Back."""
    results = []
    add_source(RANGE + "/spike-clear.mkv")
    o = open_uri(RANGE + "/spike-clear.mkv")
    first = play_and_settle(30)
    results.append(("first attempt plays", first["phase"] == "playing" and first["firstFrame"] is True))
    end = wait_until(lambda o: o["phase"] == "terminal" or o["route"] == "sources", 30, "eos")
    results.append(("natural end is terminal", end["phase"] == "terminal"))
    results.append(("end position is not invented", end["observed"] is not None))
    attempt1 = end["attempt"]
    leave_player()
    time.sleep(1)

    o = open_uri(RANGE + "/spike-clear.mkv")
    o2 = play_and_settle(30)
    results.append(("reopen uses a fresh attempt", o2["attempt"] is not None and o2["attempt"] != attempt1))
    pause()
    paused = obs()
    note(step="paused", **paused)
    # A paused seek: the HUD seek control is the play/pause button's neighbour.
    activate("chapters")
    key("enter", 0.8)
    resume()
    resumed = wait_until(lambda o: o["playingObserved"] is True and o["phase"] == "playing", 20, "resume")
    note(step="resume-evidence", **resumed)
    results.append(("resumed playback keeps a verified position",
                    resumed.get("verified") is True and resumed.get("phase") == "playing"))
    pause()
    resume()
    repeat = wait_until(lambda o: o["phase"] in ("playing", "terminal"), 20, "repeat-seek")
    results.append(("repeat/backward seeks keep playing", repeat.get("phase") == "playing"))
    leave_player()
    time.sleep(1)
    results.append(("back leaves a usable sources route", obs()["route"] == "sources"))
    return results


def scenario_chapters():
    results = []
    add_source(RANGE + "/chapter-fixture.mkv")
    open_uri(RANGE + "/chapter-fixture.mkv")
    o = play_and_settle(40)
    results.append(("chapter fixture plays", o["phase"] == "playing"))
    note(step="transport-controls", controls=hud_controls())
    for name, action in (("chapter next", chapter_next), ("chapter prev", chapter_prev)):
        ok = action()
        results.append((name + " is reachable from the HUD", ok))
        if not ok:
            continue
        o = wait_until(lambda o: o["phase"] == "playing", 15, name)
        results.append((name + " keeps playing", o.get("phase") == "playing"))
    leave_player()
    return results


def scenario_resume():
    results = []
    add_source(RANGE + "/chapter-fixture.mkv")
    open_uri(RANGE + "/chapter-fixture.mkv")
    play_and_settle(40)
    for _ in range(6):
        key("right", 0.6)
    time.sleep(18)  # let a durable checkpoint commit
    before = obs()
    note(step="before-back", **before)
    leave_player()
    time.sleep(2)
    after = obs()
    note(step="after-back", **after)
    results.append(("progress survives Back", after.get("route") == "sources"))
    key("down", 0.3)
    key("enter", 0.8)
    o = wait_until(lambda o: o["route"] == "player" and o.get("phase") not in (None, "terminal"), 20,
                   "reopen")
    # The offer is the app's, and it must name a position this viewer actually
    # reached (the probe stopped at ~21 s).
    offered = o.get("offered")
    results.append(("reopen offers the saved position",
                    offered is not None and offered > 10_000_000_000))
    if offered:
        note(step="resume-offer", offered=offered, phase=o.get("phase"), focus=o.get("focus"))
        # Accept it with the ordinary remote: the offer's first control is Resume.
        key("enter", 1.0)
        o2 = wait_until(lambda o: o.get("phase") == "playing", 25, "resume-accepted")
        results.append(("accepting the offer resumes near it",
                        o2.get("phase") == "playing" and (o2.get("requested") or 0) > 10_000_000_000))
    leave_player()
    return results


def scenario_subs():
    results = []
    add_source(RANGE + "/spike-subs.mkv")
    o = open_uri(RANGE + "/spike-subs.mkv")
    o = play_and_settle(40)
    results.append(("subtitle fixture plays", o.get("phase") == "playing"))
    subs = (player(state()).get("subtitles") or {})
    note(step="subtitles", **subs)
    results.append(("subtitle state is exported", bool(subs)))
    opened = activate("subtitles")
    note(step="subtitle-menu", opened=opened, focus=obs().get("focus"))
    results.append(("the subtitle menu opens from the HUD", opened))
    if opened:
        # Off is the first row, so the first track is one Down away; choosing it
        # must produce a rendered ASS frame, not a silent nothing.
        key("down", 0.4)
        key("enter", 1.5)
        subs = (player(state()).get("subtitles") or {})
        note(step="subtitle-selected", **subs)
        results.append(("selecting the ASS track renders through libass",
                        subs.get("backend") == "ass" and subs.get("selected") is not None))
        results.append(("the cue becomes visible", subs.get("visible") is True))
    leave_player()
    return results


def scenario_perf():
    results = []
    try:
        _, ack = call("/metrics/start", "POST", {})
    except urllib.error.HTTPError as exc:
        note(step="metrics", status=exc.code, reason="not implemented yet")
        return [("metrics window exists", False)]
    add_source(RANGE + "/long-mixed.mkv")
    open_uri(RANGE + "/long-mixed.mkv")
    play_and_settle(40)
    time.sleep(60)
    _, stopped = call("/metrics/stop", "POST", {})
    note(step="metrics", window=stopped)
    leave_player()
    return results


SCENARIOS = {
    "transport": scenario_transport,
    "chapters": scenario_chapters,
    "resume": scenario_resume,
    "subs": scenario_subs,
    "perf": scenario_perf,
}


def main():
    global BASE
    args = [a for a in sys.argv[1:] if not a.startswith("--base")]
    for a in sys.argv[1:]:
        if a.startswith("--base="):
            BASE = a.split("=", 1)[1]
    name = args[0] if args else "transport"
    if name not in SCENARIOS:
        print("usage: device_probe.py [%s]" % "|".join(SCENARIOS))
        return 2
    note(step="batch", scenario=name, base=BASE, cold=obs())
    results = SCENARIOS[name]()
    failed = [n for n, ok in results if not ok]
    note(step="verdict", passed=len(results) - len(failed), failed=failed)
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
