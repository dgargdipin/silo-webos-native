#!/usr/bin/env python3
"""Tiny range-capable HTTP server for the on-TV range spike (M1 task 12).

Serves one file (default spike-clear.mkv in this dir) with 206 +
Content-Range on Range requests, plus 307 /redir -> /<file>.
Usage: python range_server.py [port] [file]   (default port 8765)
Deployed to the Windows laptop; run there so the TV can reach it
over LAN. Delete/quit with Ctrl-C.
"""
import hashlib
import os
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
TARGET = sys.argv[2] if len(sys.argv) > 2 else "spike-clear.mkv"

# Two modes, because the device batches need more than one fixture and the
# owner's firewall rule names a single port:
#   TARGET is a file  -> that one file (original behaviour, /redir included)
#   TARGET is a dir   -> every regular file directly inside it, read per request
if os.path.isdir(TARGET):
    ROOT = os.path.abspath(TARGET)
    FILE = None
    DATA = b""
    print(f"range_server: serving {ROOT} on 0.0.0.0:{PORT}", flush=True)
else:
    ROOT = None
    FILE = os.path.basename(TARGET)
    DATA = open(TARGET, "rb").read()
    print(f"range_server: serving {FILE} ({len(DATA)} bytes) on 0.0.0.0:{PORT}", flush=True)


def omit_validator(name):
    """Test hook: a name starting with `noetag-` is served without a validator.

    Real links exist whose server sends neither ETag nor Last-Modified; the app
    must still offer resume, explicitly marked as unverified. This lets a device
    batch exercise that path without a second server or firewall rule.
    """
    return os.path.basename(name).startswith("noetag-")


def etag_for(data):
    """A strong validator for the bytes we are about to serve.

    Real CDNs send one; the fixtures must too, otherwise the client cannot prove
    representation continuity and (correctly) refuses to treat the link as a
    durable identity - which silently disables resume.
    """
    return '"' + hashlib.sha256(data).hexdigest()[:32] + '"'


def payload_for(name):
    """The bytes this request names, or None when it names nothing we serve."""
    if ROOT is None:
        return DATA if name == FILE else None
    if not name or "/" in name or "\\" in name or name in (".", ".."):
        return None
    path = os.path.join(ROOT, name)
    if not os.path.isfile(path):
        return None
    with open(path, "rb") as fh:
        return fh.read()

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        name = self.path.lstrip("/").split("?", 1)[0]
        if self.path == "/redir" and FILE is not None:
            self.send_response(307); self.send_header("Location", "/" + FILE)
            self.send_header("Content-Length", "0"); self.end_headers(); return
        DATA = payload_for(name)
        if DATA is None:
            self.send_response(404); self.send_header("Content-Length", "0"); self.end_headers(); return
        rng = self.headers.get("Range", "")
        if rng.startswith("bytes=") and "-" in rng:
            s, _, e = rng[6:].partition("-")
            start = int(s) if s else 0
            end = int(e) if e else len(DATA) - 1
            end = min(end, len(DATA) - 1)
            body = DATA[start:end + 1]
            self.send_response(206)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(DATA)}")
            self.send_header("Accept-Ranges", "bytes")
            if not omit_validator(name):
                self.send_header("ETag", etag_for(DATA))
            self.end_headers(); self.wfile.write(body); return
        self.send_response(200)
        self.send_header("Content-Length", str(len(DATA)))
        self.send_header("Accept-Ranges", "bytes")
        if not omit_validator(name):
            self.send_header("ETag", etag_for(DATA))
        self.end_headers(); self.wfile.write(DATA)

HTTPServer(("0.0.0.0", PORT), H).serve_forever()
