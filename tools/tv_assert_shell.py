#!/usr/bin/env python3
"""Scripted home-route QA over the debug API.

Usage:
  tv_assert_shell.py --binary build-host/silo [--out DIR] [--host HOST]

Starts `silo --headless` with temporary gate files on an ephemeral port, then
asserts the remote-driven browsing flow, tree projection, screenshots, auth and
error codes. The M2 demonstration shell is a component with a paint golden, not
a route, so this walk covers what a viewer can actually reach: Home (the landing
route), the source list behind it, the add screen, and Back at the top.

Works against the host binary now and the same assertions can be pointed at the
TV tunnel later (--base-url). Exit 0 only when every assertion passes. The child
is always terminated.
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

# Home route walk: (name, key, expected focus, expected status, expected route)
STEPS = [
    # Empty Home focuses its only action card; Up enters the root top bar.
    ("cold", None, "home-add", None),
    ("bar-home", "up", "topbar-home", None),
    ("bar-search", "left", "topbar-search", None),
    ("bar-home-again", "right", "topbar-home", None),
    ("bar-sources", "right", "topbar-sources", None),
    ("open-sources", "enter", None, None, "sources"),
    # The list has one focusable row: the add row.
    ("list-down", "down", "source-add", ""),
    ("enter", "enter", None, None, "add-source"),
    # Cancelling the add screen returns to the list it came from.
    ("back", "back", "source-add", ""),
    # Back from the list returns Home, where the viewer left it.
    ("back-home", "back", None, None, "home"),
    # Back on the landing Home route opens the native Exit confirmation;
    # Cancel restores Home focus without exiting.
    ("exit-confirm", "back", "exit-confirm-cancel", None),
    ("cancel-exit", "back", "home-add", None),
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
    e = element(state, "sources-status")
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
        check(state.get("route") == "home", "home is the landing route")
        check(state.get("focusedElement") == "home-add", "cold launch focuses the add card")
        els = {e["id"]: e for e in state["elements"]}
        check(els["home-root"]["parentId"] is None, "root parentId is null")
        check(els["topbar"]["parentId"] == "topbar-slot", "root top bar is present")
        check(els["topbar-wordmark"]["text"] == "SILO", "wordmark is Silo")
        check(els["topbar"]["rect"] == {"x": 88, "y": 56, "w": 1744, "h": 64},
              "top bar logical rect")
        check(els["home-marquee"]["parentId"] == "home-root", "marquee parent is Home root")
        check(els["home-marquee-synopsis"]["text"] ==
              "No titles yet. Add a source to get started.", "honest empty state")
        check(els["home-add"]["parentId"] == "home-rows", "add card parent is the action row")
        check(state.get("rails") == [], "no rail is drawn without data")
        check(els["home-add"]["rect"] == {"x": 88, "y": 596, "w": 260, "h": 64},
              "add card logical rect")
        check(all(e["visible"] for e in state["elements"]), "all home elements visible")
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
        focus_rect = els["home-add"]["rect"]
        focal_x = focus_rect["x"] + focus_rect["w"] // 2
        focal_y = focus_rect["y"] + focus_rect["h"] // 2
        check(probe(png, decode, focal_x, focal_y) == FOCUSED,
              "initial focus probe is focused color")
        check(probe(png, decode, 10, 10) == CLEAR, "initial non-focus probe is clear")

        # --- scripted remote walk ---
        list_rects = []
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
            if st.get("route") == "sources":
                list_rects.append(element(st, "source-add")["rect"])

        # --- the walk ended on Home, and the list's rows never moved ---
        check(len(list_rects) >= 2, "the walk visited the source list twice")
        check(all(r == list_rects[0] for r in list_rects), "rects stable across the walk")
        time.sleep(0.15)  # settle the 120ms easing before the probe
        code, png = http(base, "/screenshot")
        check(code == 200, "settled /screenshot 200")
        (out / "settled-home.png").write_bytes(png)
        st = json.loads(http(base, "/state")[1])
        focus_el = element(st, st.get("focusedElement", ""))
        check(focus_el is not None, "settled focus element is visible")
        if focus_el is not None:
            r = focus_el["rect"]
            check(probe(png, decode, r["x"] + r["w"] // 2, r["y"] + r["h"] // 2) == FOCUSED,
                  "home: focus is painted on the focused element")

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
        print(f"home route QA PASS ({len(transcript)} assertions); artifacts in {out}")
        return 0
    except Failure as e:
        transcript.append("FAIL " + str(e))
        (out / "transcript.txt").write_text("\n".join(transcript) + "\n")
        print(f"home route QA FAILED: {e}", file=sys.stderr)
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
