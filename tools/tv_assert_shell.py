#!/usr/bin/env python3
"""Scripted shell QA over the debug API.

Usage:
  tv_assert_shell.py --binary build-host/silo [--out DIR] [--host HOST]

Starts `silo --headless` with temporary gate files on an ephemeral port, then
asserts the remote-driven shell flow, tree projection, screenshots, auth and
error codes. Works against the host binary now and the same assertions can be
pointed at the TV tunnel later (--base-url).

Exit 0 only when every assertion passes. The child is always terminated.
"""
import argparse
import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

TOKEN = "qa-token"

# Shell focus walk from the M2 plan: (name, key, expected focus, expected status)
STEPS = [
    ("cold", None, "shell-one", ""),
    ("right", "right", "shell-two", ""),
    ("right-clamp", "right", "shell-two", ""),
    ("enter", "enter", "shell-two", "Enter Two"),
    ("longpress", "longpress", "shell-two", "Held Two"),
    ("left", "left", "shell-one", "Held Two"),
    ("down", "down", "shell-three", "Held Two"),
    ("up", "up", "shell-one", "Held Two"),
    # The shell is a destination, not a trap: Back leaves it for the source
    # list. (The M2 milestone originally asserted that Back only updated the
    # status line; the app's navigation contract has since changed.)
    ("back", "back", None, None, "sources"),
]

FOCUSED = (0x31, 0x54, 0x71, 255)
CLEAR = (0x12, 0x34, 0x56, 255)


class Failure(Exception):
    pass


def load_decoder():
    tools = Path(__file__).resolve().parent.parent / "tools" / "tv_assert_frame.py"
    spec = __import__("importlib.util", fromlist=["util"]).spec_from_file_location("tv_assert_frame", tools)
    module = __import__("importlib.util", fromlist=["util"]).module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.decode_png_rgba


def http(base, path, token=TOKEN, method="GET", body=None):
    req = urllib.request.Request(base + path, method=method)
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    data = None
    if body is not None:
        data = json.dumps(body).encode()
        req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, data=data, timeout=10) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def start_headless(binary, workdir):
    gate = Path(workdir) / "gate"
    gate.mkdir(parents=True, exist_ok=True)
    (gate / "debugapi.enabled").touch()
    (gate / "debugapi.token").write_text(TOKEN)
    env = dict(os.environ, SILO_DEBUG_DIR=str(gate), SILO_DEBUG_PORT="0")
    proc = subprocess.Popen([binary, "--headless"], env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    lines = queue.Queue()

    def reader():
        for line in proc.stdout:
            lines.put(line)

    threading.Thread(target=reader, daemon=True).start()
    deadline = time.time() + 10
    port = None
    seen = []
    while time.time() < deadline and port is None:
        try:
            line = lines.get(timeout=0.2)
        except queue.Empty:
            continue
        seen.append(line.strip())
        marker = "listening on port "
        if marker in line:
            port = int(line.split(marker)[1].split()[0])
        if proc.poll() is not None:
            break
    if port is None:
        proc.terminate()
        raise Failure(f"debug server did not start; output={seen}")
    return proc, f"http://127.0.0.1:{port}"


def wait_for(fn, timeout=3.0, interval=0.05, what="condition"):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        last = fn()
        if last:
            return last
        time.sleep(interval)
    raise Failure(f"timeout waiting for {what} (last={last})")


def element(state, element_id):
    for e in state.get("elements", []):
        if e["id"] == element_id:
            return e
    return None


def status_text(state):
    e = element(state, "shell-status")
    return e["text"] if e else None


def probe(png, decode, x, y):
    w, h, px = decode(png)
    return tuple(px[(y * w + x) * 4:(y * w + x) * 4 + 4])


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", help="host silo binary to launch")
    ap.add_argument("--base-url", help="existing debug endpoint (e.g. TV tunnel)")
    ap.add_argument("--out", default=None, help="artifact directory")
    args = ap.parse_args()
    if not args.binary and not args.base_url:
        ap.error("one of --binary or --base-url is required")
    if not args.binary and args.base_url is None:
        ap.error("--base-url needs a value")

    out = Path(args.out or tempfile.mkdtemp(prefix="m2-qa-"))
    out.mkdir(parents=True, exist_ok=True)
    transcript = []
    proc = None
    workdir = tempfile.mkdtemp(prefix="m2-qa-run-")
    try:
        if args.binary:
            proc, base = start_headless(args.binary, workdir)
        else:
            base = args.base_url.rstrip("/")
        decode = load_decoder()

        def check(cond, what):
            transcript.append(("PASS" if cond else "FAIL") + " " + what)
            if not cond:
                raise Failure(what)

        # --- initial snapshot and tree projection ---
        code, body = http(base, "/state")
        check(code == 200, "GET /state 200")
        state = json.loads(body)
        (out / "initial.json").write_bytes(body)
        check(state.get("route") == "shell", "route is shell")
        check(state.get("focusedElement") == "shell-one", "cold launch focuses shell-one")
        els = {e["id"]: e for e in state["elements"]}
        check(els["shell-root"]["parentId"] is None, "root parentId is null")
        check(els["shell-title"]["parentId"] == "shell-root", "title parent is root")
        check(els["shell-one"]["parentId"] == "shell-row-a", "button parent is its row")
        check(els["shell-one"]["rect"] == {"x": 88, "y": 144, "w": 192, "h": 72}, "button logical rect")
        check(all(e["visible"] for e in state["elements"]), "all shell elements visible")
        check(state.get("presentErrors") == 0, "zero present errors")
        frames_before = state.get("frames")
        time.sleep(0.2)
        code, body = http(base, "/state")
        check(json.loads(body).get("frames") > frames_before, "frame counter advances")

        # --- settled initial screenshot: focused button is lifted ---
        time.sleep(0.15)
        code, png = http(base, "/screenshot")
        check(code == 200 and png[:8] == b"\x89PNG\r\n\x1a\n", "initial /screenshot is a PNG")
        (out / "initial.png").write_bytes(png)
        w, h, _ = decode(png)
        check((w, h) == (1920, 1080), "screenshot is 1920x1080")
        check(probe(png, decode, 96, 136) == FOCUSED, "initial focus probe is focused color")
        check(probe(png, decode, 310, 136) == CLEAR, "initial non-focus probe is clear")

        # --- scripted remote walk ---
        shell_state = None
        for step in STEPS:
            name, key, want_focus, want_status = step[:4]
            want_route = step[4] if len(step) > 4 else None
            if key:
                code, body = http(base, "/input", method="POST", body={"key": key})
                check(code == 200, f"input {name} accepted")
                admitted = json.loads(body)
                check(admitted.get("queued") is True and admitted.get("id", 0) > 0
                      and admitted.get("key") == key and "ok" not in admitted,
                      f"input {name} response")
            def settled():
                st = json.loads(http(base, "/state")[1])
                # wait_for accepts a truthy value: only return once everything
                # this step claims is actually observed.
                if want_route is not None:
                    return st if st.get("route") == want_route else None
                return st if (st["focusedElement"] == want_focus and
                              status_text(st) == want_status) else None
            st = wait_for(settled, what=f"{name} focus/status/route")
            if want_route is not None:
                check(st.get("route") == want_route, f"{name} route == {want_route}")
            else:
                check(st["focusedElement"] == want_focus, f"{name} focus == {want_focus}")
                check(status_text(st) == want_status, f"{name} status == {want_status!r}")
            if st.get("route") == "shell":
                shell_state = st
            if name == "right":
                time.sleep(0.15)  # settle the 120ms easing before probes
                code, png = http(base, "/screenshot")
                check(code == 200, "right /screenshot 200")
                (out / "settled-right.png").write_bytes(png)
                check(probe(png, decode, 310, 136) == FOCUSED, "right: new focus lifted")
                check(probe(png, decode, 96, 136) == CLEAR, "right: old focus back to clear")

        # --- logical rects never change with focus/animation ---
        check(shell_state is not None, "the walk observed the shell route")
        check(element(shell_state, "shell-one")["rect"] == element(state, "shell-one")["rect"],
              "rects stable across the walk")

        # --- reads have no input side effects ---
        focus_before = json.loads(http(base, "/state")[1])["focusedElement"]
        http(base, "/state")
        http(base, "/screenshot")
        code, body = http(base, "/state")
        check(json.loads(body)["focusedElement"] == focus_before, "reads generate no input")

        # --- auth and error codes on every endpoint ---
        for path, method, payload in [("/state", "GET", None), ("/screenshot", "GET", None),
                                      ("/input", "POST", {"key": "right"})]:
            for token in (None, "wrong"):
                code, _ = http(base, path, token=token, method=method, body=payload)
                check(code == 401, f"{path} with {'no' if token is None else 'bad'} token -> 401")
        code, _ = http(base, "/input", method="POST", body={"key": "nonsense"})
        check(code == 400, "invalid key -> 400")

        # --- artifacts ---
        (out / "transcript.txt").write_text("\n".join(transcript) + "\n")
        print(f"m2 shell QA PASS ({len(transcript)} assertions); artifacts in {out}")
        return 0
    except Failure as e:
        transcript.append("FAIL " + str(e))
        (out / "transcript.txt").write_text("\n".join(transcript) + "\n")
        print(f"m2 shell QA FAILED: {e}", file=sys.stderr)
        return 1
    finally:
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
