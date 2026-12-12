#!/usr/bin/env python3
"""Evidence-collecting TV run wrapper (replaces ad-hoc /tmp/fastrun*.sh).

A run is identified, snapshotted, classified and archived before anything is
cleaned up. Everything device-specific (staging, launch, cleanup) is passed in
as a command; this file contains no credentials, host names or tokens, and the
debug token is never written to the artifacts.

  SILO_DEBUG_TOKEN=... tools/tv_run.py --fixture a.mkv --binary silo.ipk \
      --stage-cmd './tools/stage-tv.sh' --launch-cmd './tools/launch-tv.sh' \
      --cleanup-cmd './tools/close-tv.sh'

Token: SILO_DEBUG_TOKEN or --token-file (never logged).
Exit: 0 only for outcome "ok"; every other outcome is nonzero and named in
out/final.json (machine-readable, distinct per failure class).

/state groups (audit section 4.2) are normalized in normalize_state(): fields
the app does not expose stay null. Unknown data is never guessed -- in
particular audio.presentedPtsNs is never filled from the video clock.
"""
import argparse
import fcntl
import hashlib
import json
import os
import subprocess
import sys
import time
import urllib.request

TERMINAL_LOG_MARKERS = ("spike: done", "spike-failed")


# ---------------------------------------------------------------- helpers


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def mono_ms():
    return time.monotonic() * 1000.0


def player_of(state):
    p = state.get("player") if isinstance(state, dict) else None
    return p if isinstance(p, dict) else {}


def as_int(value):
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, float):
        return int(value)
    return None


# ------------------------------------------------------- state normalization


def normalize_state(state, run_meta, seq, elapsed_ms):
    """Map the current /state into the audit 4.2 minimum groups.

    Every value the app does not publish is null; nothing is inferred from a
    different stream (see audio.presentedPtsNs).
    """
    p = player_of(state)
    raw_run = state.get("run") if isinstance(state.get("run"), dict) else {}
    session_raw = state.get("session") if isinstance(state.get("session"), dict) else {}
    video_raw = state.get("video") if isinstance(state.get("video"), dict) else {}
    pres = as_int(p.get("presentationPtsNs"))
    if pres is not None and pres < 0:
        pres = None
    last_video = as_int(p.get("lastFedVideoPtsNs"))
    last_audio = as_int(p.get("lastFedAudioPtsNs"))

    def lead(last):
        if pres is None or last is None or last < 0:
            return None
        return round((pres - last) / 1e6, 3)

    first_failure = None
    if p.get("startupFailed"):
        first_failure = "startup-failed: " + str(p.get("lastError") or "")
    elif p.get("lastError"):
        first_failure = str(p["lastError"])

    return {
        "run": {
            "id": raw_run.get("id", run_meta.get("id")),
            "idSource": "app" if raw_run.get("id") else run_meta.get("idSource"),
            "gitSha": raw_run.get("gitSha"),
            "binarySha256": run_meta.get("binarySha256"),
            "fixtureSha256": run_meta.get("fixtureSha256"),
            "firmware": raw_run.get("firmware"),
            "platformCode": as_int(p.get("platformCode")),
            "elapsedMs": round(elapsed_ms, 1),
            "snapshotSeq": seq,
        },
        "session": {
            "generation": session_raw.get("generation"),
            "segment": session_raw.get("segment"),
            "stage": session_raw.get("stage") or ("playing" if p.get("playing") else None),
            "playAccepted": bool(p.get("startSegmentAccepted")) if "startSegmentAccepted" in p else None,
            "playingObserved": bool(p.get("playing")) if "playing" in p else None,
            "firstFailure": first_failure,
            "outcome": session_raw.get("outcome"),
        },
        "video": {
            "streamIndex": None,
            "codec": video_raw.get("codec"),
            "width": as_int(p.get("maxResWidth")),
            "height": as_int(p.get("maxResHeight")),
            "lastAcceptedPtsNs": last_video,
            "maxAcceptedEndNs": None,
            "presentationPtsNs": pres,
            "queuePackets": None,
            "feedFull": as_int(p.get("bufferFullEvents")),
            "acceptedLeadMs": lead(last_video),
        },
        "audio": {
            "streamIndex": None,
            "sourceCodec": None,
            "wireCodec": None,
            "profile": None,
            "channels": None,
            "sampleRate": None,
            "lastAcceptedPtsNs": last_audio,
            "acceptedLeadMs": lead(last_audio),
            # The shared pipeline clock is not proof of audio output; keep it
            # separate and never copy the video PTS into it (audit 4.4).
            "presentedPtsNs": None,
            "bufferUsedBytes": None,
            "bufferTotalBytes": None,
            "trackSelected": as_int(p.get("activeAudioStream")),
        },
        "output": {
            "windowExported": str(state.get("route", "")).endswith(":exported"),
            "overlayClearAlpha": None,
            "videoVisibleVerified": None,
            "audioAudibleVerified": None,
        },
        "counters": {
            "loads": as_int(p.get("loads")),
            "loadCompleted": as_int(p.get("loadCompleted")),
            "unloads": as_int(p.get("unloads")),
            "unloadCompleted": as_int(p.get("unloadCompleted")),
            "frameReady": as_int(p.get("frameReady")),
            "errors": as_int(p.get("errors")),
            "feedOk": as_int(p.get("feedOk")),
            "feedErrors": as_int(p.get("feedErrors")),
            "fedVideoPackets": as_int(p.get("fedVideoPackets")),
            "fedAudioPackets": as_int(p.get("fedAudioPackets")),
            "endOfStream": as_int(p.get("endOfStream")),
            "eosSettled": bool(p.get("eosSettled")) if "eosSettled" in p else None,
            "droppedFrames": as_int(p.get("droppedFrames")),
            "lastEvent": p.get("lastEvent"),
            "lastError": p.get("lastError"),
        },
    }


# ------------------------------------------------------------- event history


class EventHistory:
    """Reconstruct chronology from the bounded /state.log ring.

    Each poll returns the last N lines. The longest overlap with what we
    already have is appended. When the ring wrapped (no overlap) the merge is
    discontinuous: the whole batch is appended and one discontinuity counted,
    because the exact number of lost lines cannot be known from a ring.
    """

    def __init__(self):
        self.lines = []
        self.discontinuities = 0

    def update(self, batch):
        if not batch:
            return
        best = 0
        for n in range(min(len(batch), len(self.lines)), 0, -1):
            if self.lines[-n:] == batch[:n]:
                best = n
                break
        if best == 0 and self.lines:
            self.discontinuities += 1
            self.lines.extend(batch)
        else:
            self.lines.extend(batch[best:])

    def as_dict(self):
        return {"lines": self.lines, "discontinuities": self.discontinuities}


# --------------------------------------------------------------- classifiers


def classify(snap, raw, args, first_seen_ms, now_ms, ever_reachable,
             consecutive_http_failures, fixture_present, binary_present, run_id_changed):
    """Return (outcome, detail) or (None, None).

    Rule order is deliberate: identity and input evidence come before playback
    criteria, and "ok" is only returned for a terminal state.
    """
    c = snap["counters"]
    p = player_of(raw)
    log = " ".join(raw.get("log") or []) if isinstance(raw.get("log"), list) else ""
    elapsed = now_ms - first_seen_ms
    if not fixture_present:
        return "missing-file", "fixture not found: " + str(args.fixture)
    if not binary_present:
        return "missing-file", "binary not found: " + str(args.binary)
    if ever_reachable and consecutive_http_failures >= 3:
        return "crash", "state endpoint stopped answering after being reachable"
    if not ever_reachable and elapsed > args.deadline_ms:
        return "http-error", "state endpoint never answered"
    if run_id_changed:
        return "run-id-changed", run_id_changed
    if args.expect_codec:
        codec = snap["video"]["codec"]
        if codec is None:
            return "codec-unverified", "app exposes no stream codec in /state"
        if str(codec).lower() != args.expect_codec.lower():
            return "codec-mismatch", "expected %s got %s" % (args.expect_codec, codec)
    if c["feedErrors"] and not args.allow_feed_errors:
        return "rejected-feed", "feedErrors=%d" % c["feedErrors"]
    if p.get("startupFailed"):
        return "rejected-feed", "startup failed: " + str(p.get("lastError") or "")
    fed_video = c["fedVideoPackets"] or 0
    frames = c["frameReady"] or 0
    if frames == 0 and fed_video >= args.zero_frame_packets and elapsed > args.zero_frame_after_ms:
        return "zero-frame-timeout", "fedVideoPackets=%d frameReady=0 after %dms" % (
            fed_video, args.zero_frame_after_ms)
    terminal = (any(m in log for m in TERMINAL_LOG_MARKERS)
                or bool(c["unloadCompleted"]) or c["eosSettled"] is True)
    identity_ok = args.allow_host_run_id or snap["run"]["idSource"] == "app"
    if terminal:
        if args.expect_unload and not c["unloadCompleted"]:
            return "rejected-criteria", "terminal without unloadCompleted"
        if args.expect_eos and not c["eosSettled"]:
            return "rejected-criteria", "terminal without eosSettled"
        if args.expect_min_frames and frames < args.expect_min_frames:
            return "rejected-criteria", "frameReady=%d < %d" % (frames, args.expect_min_frames)
        if args.expect_video_packets and fed_video < args.expect_video_packets:
            return "rejected-criteria", "fedVideoPackets=%d < %d" % (fed_video,
                                                                     args.expect_video_packets)
        if c["errors"] is not None and c["errors"] > args.max_errors:
            return "rejected-criteria", "errors=%d > %d" % (c["errors"], args.max_errors)
        if "spike-failed" in log:
            return "rejected-criteria", "app reported spike-failed"
        if not identity_ok:
            return "run-id-unavailable", "app /state has no run.id (host identity only)"
        return "ok", "terminal reached"
    if elapsed > args.deadline_ms:
        if fed_video and frames == 0:
            return "zero-frame-timeout", "no frame in %dms" % args.deadline_ms
        if not identity_ok:
            return "run-id-unavailable", "app /state has no run.id (host identity only)"
        return "timeout", "no terminal state in %dms" % args.deadline_ms
    return None, None


# --------------------------------------------------------------------- HTTP


def fetch_state(url, token, timeout=6.0):
    req = urllib.request.Request(url, headers={"Authorization": "Bearer " + token} if token else {})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8", "replace"))


# --------------------------------------------------------------------- lease


class Lease:
    """Exclusive device-run lease: one runner at a time per lease file."""

    def __init__(self, path):
        self.path = path
        self.fd = None

    def acquire(self):
        os.makedirs(os.path.dirname(self.path) or ".", exist_ok=True)
        self.fd = os.open(self.path, os.O_RDWR | os.O_CREAT, 0o644)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(self.fd)
            self.fd = None
            return False
        os.ftruncate(self.fd, 0)
        os.write(self.fd, ("pid=%d started=%s\n" % (os.getpid(), time.ctime())).encode())
        return True

    def release(self):
        if self.fd is not None:
            fcntl.flock(self.fd, fcntl.LOCK_UN)
            os.close(self.fd)
            self.fd = None


# ---------------------------------------------------------------- self-test


def _selftest_args(**over):
    base = dict(fixture="f.mkv", binary="b.ipk", expect_codec="",
                allow_feed_errors=False, zero_frame_packets=30,
                zero_frame_after_ms=2000, deadline_ms=5000, expect_unload=True,
                expect_eos=True, expect_min_frames=10, expect_video_packets=0,
                max_errors=0, allow_host_run_id=False)
    base.update(over)
    return argparse.Namespace(**base)


def self_test():
    """Host-only proof that outcomes are distinct and normalization is honest."""
    a = _selftest_args()

    def raw(**player):
        return {"route": "spike", "player": player, "log": []}

    def snap(r):
        return normalize_state(r, {"id": "run-1", "idSource": "app"}, 1, 100.0)

    t = 10000.0
    good = raw(frameReady=12, unloadCompleted=1, eosSettled=True, presentationPtsNs=10,
               lastFedVideoPtsNs=9, fedVideoPackets=20, errors=0)
    cases = [
        ("ok", good, a, True, True, 0, None),
        ("codec-mismatch", {"route": "spike", "video": {"codec": "AV1"}, "player": {"frameReady": 1},
                            "log": []}, _selftest_args(expect_codec="H265"), True, True, 0, None),
        ("missing-file", good, a, False, True, 0, None),
        ("zero-frame-timeout", raw(frameReady=0, fedVideoPackets=40), a, True, True, 0, None),
        ("rejected-feed", raw(frameReady=0, feedErrors=2), a, True, True, 0, None),
        ("timeout", raw(frameReady=0, fedVideoPackets=0), a, True, True, 0, None),
        ("crash", raw(frameReady=1), a, True, True, 3, None),
        ("run-id-changed", good, a, True, True, 0, "run.id changed"),
    ]
    seen = {}
    failures = []
    for want, state, case_args, fixture, binary, http_fails, rid_changed in cases:
        got, detail = classify(snap(state), state, case_args, t, t + 6000, True,
                               http_fails, fixture, binary, rid_changed)
        seen[want] = got
        if got != want:
            failures.append("%s -> %s (%s)" % (want, got, detail))
    # No app run.id: distinct identity outcome unless explicitly allowed.
    got, _ = classify(snap(good), good, _selftest_args(), t, t + 6000, True, 0, True, True, None)
    host = normalize_state(good, {"id": "host-1", "idSource": "host"}, 1, 1.0)
    got_host, _ = classify(host, good, _selftest_args(), t, t, True, 0, True, True, None)
    if got_host != "run-id-unavailable":
        failures.append("run-id-unavailable -> " + str(got_host))
    if got != "ok":
        failures.append("app identity ok -> " + str(got))
    # Honesty: unknown audio presentation stays null, leads are separate.
    n = snap(raw(presentationPtsNs=5000000000, lastFedAudioPtsNs=4000000000,
                 lastFedVideoPtsNs=4500000000))
    if n["audio"]["presentedPtsNs"] is not None:
        failures.append("audio.presentedPtsNs must stay null")
    if n["audio"]["acceptedLeadMs"] != 1000.0 or n["video"]["acceptedLeadMs"] != 500.0:
        failures.append("stream leads wrong: %r %r" % (n["audio"]["acceptedLeadMs"],
                                                      n["video"]["acceptedLeadMs"]))
    if n["audio"]["bufferUsedBytes"] is not None or n["run"]["firmware"] is not None:
        failures.append("unknown fields must be null")
    if n["output"]["videoVisibleVerified"] is not None:
        failures.append("output verification must not be claimed")
    # Event chronology: overlap appended once, wrap counted as a discontinuity.
    h = EventHistory()
    h.update(["a", "b", "c"])
    h.update(["b", "c", "d"])
    h.update(["x", "y"])
    if h.lines != ["a", "b", "c", "d", "x", "y"] or h.discontinuities != 1:
        failures.append("event history: %r disc=%d" % (h.lines, h.discontinuities))
    for f in failures:
        print("SELFTEST FAIL:", f)
    if failures:
        return 1
    print("SELFTEST PASS:", len(seen), "distinct outcomes, normalization honest")
    return 0


# ----------------------------------------------------------------------- main


def run_cmd(cmd, env=None, label=""):
    if not cmd:
        return 0
    print("== %s: %s" % (label, cmd), flush=True)
    return subprocess.call(cmd, shell=True, env={**os.environ, **(env or {})})


def write_json(path, value):
    with open(path, "w") as f:
        json.dump(value, f, indent=2)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--state-url", default="http://127.0.0.1:1997/state")
    ap.add_argument("--token-file", default="")
    ap.add_argument("--out", default="tv-run")
    ap.add_argument("--lease", default=os.path.join(os.environ.get("TMPDIR", "/tmp"),
                                                    "silo-tv-run.lease"))
    ap.add_argument("--fixture", default="")
    ap.add_argument("--binary", default="")
    ap.add_argument("--stage-cmd", default="", help="staging command; gets SILO_BINARY/SILO_FIXTURE")
    ap.add_argument("--launch-cmd", default="")
    ap.add_argument("--pre-cmd", default="", help="close/cleanup the previous app instance")
    ap.add_argument("--cleanup-cmd", default="")
    ap.add_argument("--flag", action="append", default=[], metavar="K=V",
                    help="independent app flag staged for the run (recorded)")
    ap.add_argument("--run-id", default="", help="required app run id (strict identity)")
    ap.add_argument("--allow-host-run-id", action="store_true",
                    help="when /state has no run.id, use a host id and say so")
    ap.add_argument("--timeout", type=float, default=180.0)
    ap.add_argument("--poll-interval", type=float, default=0.25)
    ap.add_argument("--settle-seconds", type=float, default=2.0,
                    help="keep observing after a successful terminal state")
    ap.add_argument("--expect-codec", default="")
    ap.add_argument("--expect-min-frames", type=int, default=0)
    ap.add_argument("--expect-video-packets", type=int, default=0)
    ap.add_argument("--max-errors", type=int, default=0)
    ap.add_argument("--expect-unload", action="store_true")
    ap.add_argument("--expect-eos", action="store_true")
    ap.add_argument("--allow-feed-errors", action="store_true")
    ap.add_argument("--zero-frame-packets", type=int, default=30)
    ap.add_argument("--zero-frame-after-ms", type=float, default=5000.0)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    args.deadline_ms = args.timeout * 1000.0
    if args.self_test:
        return self_test()

    token = os.environ.get("SILO_DEBUG_TOKEN", "")
    if args.token_file:
        with open(args.token_file) as f:
            token = f.read().strip()
    if not token:
        print("tv_run: no token (SILO_DEBUG_TOKEN or --token-file)", file=sys.stderr)
        return 2

    # Only an explicitly supplied artifact is required to exist.
    fixture_present = not args.fixture or os.path.isfile(args.fixture)
    binary_present = not args.binary or os.path.isfile(args.binary)

    lease = Lease(args.lease)
    if not lease.acquire():
        print("tv_run: lease held: " + args.lease, file=sys.stderr)
        return 3
    try:
        return run_locked(args, token, fixture_present, binary_present)
    finally:
        lease.release()


def run_locked(args, token, fixture_present, binary_present):
    stamp = time.strftime("%Y%m%d-%H%M%S")
    if os.path.isdir(args.out) and os.listdir(args.out):
        archive = args.out + ".prev-" + stamp
        os.rename(args.out, archive)
        print("tv_run: archived previous evidence -> " + archive, flush=True)
    os.makedirs(args.out, exist_ok=True)
    snaps_path = os.path.join(args.out, "snapshots.jsonl")
    final_path = os.path.join(args.out, "final.json")

    run_meta = {
        "id": args.run_id or ("host-" + stamp),
        "idSource": "expected" if args.run_id else "host",
        "binarySha256": sha256_file(args.binary) if args.binary and binary_present else None,
        "fixtureSha256": sha256_file(args.fixture) if args.fixture and fixture_present else None,
    }
    write_json(os.path.join(args.out, "manifest.json"), {
        "argv": sys.argv,
        "stateUrl": args.state_url,
        "flags": args.flag,
        "binary": args.binary or None,
        "fixture": args.fixture or None,
        "binarySha256": run_meta["binarySha256"],
        "fixtureSha256": run_meta["fixtureSha256"],
        "hostStart": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "tokenPresent": bool(token),  # never the token itself
    })

    # A supplied artifact that does not exist is an input failure: do not
    # launch, and record it as its own machine-readable outcome.
    if not fixture_present or not binary_present:
        missing = args.fixture if not fixture_present else args.binary
        final = {"outcome": "missing-file", "detail": "not found: " + missing,
                 "firstFailure": None, "runId": run_meta["id"],
                 "runIdSource": run_meta["idSource"], "runIdChanged": None,
                 "terminalSnapshotSeq": 0, "elapsedMs": 0.0,
                 "finalSnapshot": None, "events": {"lines": [], "discontinuities": 0}}
        write_json(final_path, final)
        print("OUTCOME missing-file: " + missing, flush=True)
        return 1

    # Previous instance closed, then stage exact artifacts + flags, then launch.
    run_cmd(args.pre_cmd, label="pre")
    stage_env = {"SILO_BINARY": args.binary, "SILO_FIXTURE": args.fixture,
                 "SILO_RUN_ID": run_meta["id"]}
    for flag in args.flag:
        k, _, v = flag.partition("=")
        stage_env["SILO_FLAG_" + k.replace("-", "_").upper()] = v
    run_cmd(args.stage_cmd, env=stage_env, label="stage")
    run_cmd(args.launch_cmd, env={"SILO_RUN_ID": run_meta["id"]}, label="launch")

    history = EventHistory()
    start = mono_ms()
    first_seen = None
    ever_reachable = False
    consecutive_failures = 0
    first_failure = None
    observed_run_id = None
    run_id_changed = None
    final = None
    settle_until = None
    last_snap = None
    last_raw = None
    seq = 0
    with open(snaps_path, "w") as snap_file:
        while True:
            now = mono_ms()
            seq += 1
            raw = None
            try:
                raw = fetch_state(args.state_url, token)
                consecutive_failures = 0
                ever_reachable = True
                if first_seen is None:
                    first_seen = now
            except Exception as e:  # refused, timeout, malformed JSON
                consecutive_failures += 1
                if first_seen is None:
                    first_seen = now
                first_failure = first_failure or "%s: %s" % (type(e).__name__, e)

            if raw is not None:
                raw_run = raw.get("run") if isinstance(raw.get("run"), dict) else {}
                rid = raw_run.get("id")
                if rid:
                    if observed_run_id is None:
                        observed_run_id = rid
                        run_meta["id"], run_meta["idSource"] = rid, "app"
                        if args.run_id and rid != args.run_id:
                            run_id_changed = "expected %s got %s" % (args.run_id, rid)
                    elif rid != observed_run_id:
                        run_id_changed = "run.id changed %s -> %s" % (observed_run_id, rid)
                log = raw.get("log") if isinstance(raw.get("log"), list) else []
                history.update([str(x) for x in log])
                snap = normalize_state(raw, run_meta, seq, now - start)
                if snap["session"]["firstFailure"]:
                    first_failure = first_failure or snap["session"]["firstFailure"]
                last_snap, last_raw = snap, raw
                snap_file.write(json.dumps({"hostRecvMonoMs": round(now - start, 1),
                                            "snapshot": snap, "raw": raw}) + "\n")
                snap_file.flush()

            # Classify even without a fresh state: crash (endpoint gone) and
            # deadline outcomes must not wait forever for another reply.
            if final is None and last_snap is not None:
                outcome, detail = classify(last_snap, last_raw, args, first_seen, now,
                                           ever_reachable, consecutive_failures, fixture_present,
                                           binary_present, run_id_changed)
                if outcome:
                    final = {"outcome": outcome, "detail": detail,
                             "firstFailure": first_failure,
                             "runId": run_meta["id"], "runIdSource": run_meta["idSource"],
                             "runIdChanged": run_id_changed,
                             "terminalSnapshotSeq": seq,
                             "elapsedMs": round(now - start, 1),
                             "finalSnapshot": last_snap,
                             "events": history.as_dict()}
                    write_json(final_path, final)
                    if outcome == "ok":
                        settle_until = now + args.settle_seconds * 1000.0
            elif final is not None and settle_until is not None and raw is not None:
                # Frozen statistics: the terminal snapshot is never updated; a
                # later failure only downgrades the outcome.
                frozen = final["finalSnapshot"]["counters"]
                later = last_snap["counters"]
                log = raw.get("log") if isinstance(raw.get("log"), list) else []
                worsened = (
                    (later["feedErrors"] or 0) > (frozen["feedErrors"] or 0)
                    or (later["errors"] or 0) > (frozen["errors"] or 0)
                    or (later["unloads"] or 0) != (frozen["unloads"] or 0)
                    or "spike-failed" in " ".join(str(x) for x in log))
                if worsened:
                    final["outcome"] = "post-terminal-failure"
                    final["detail"] = "failure observed after terminal state"
                    final["postTerminalSnapshot"] = last_snap
                    write_json(final_path, final)

            if final is not None and (settle_until is None or now >= settle_until):
                break
            if final is None and not ever_reachable and now - start > args.deadline_ms:
                final = {"outcome": "http-error", "detail": "state endpoint never answered",
                         "firstFailure": first_failure, "runId": run_meta["id"],
                         "runIdSource": run_meta["idSource"], "runIdChanged": run_id_changed,
                         "terminalSnapshotSeq": seq, "elapsedMs": round(now - start, 1),
                         "finalSnapshot": None, "events": history.as_dict()}
                write_json(final_path, final)
                break
            time.sleep(args.poll_interval)

    # Cleanup only after artifacts are on disk.
    final["cleanupExit"] = run_cmd(args.cleanup_cmd, label="cleanup")
    write_json(final_path, final)
    print("OUTCOME %s: %s" % (final["outcome"], final.get("detail")), flush=True)
    return 0 if final["outcome"] == "ok" else 1


if __name__ == "__main__":
    sys.exit(main())
