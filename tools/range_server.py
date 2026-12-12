#!/usr/bin/env python3
"""Tiny range-capable HTTP server for the on-TV range spike (M1 task 12).

Serves one file (default spike-clear.mkv in this dir) with 206 +
Content-Range on Range requests, plus 307 /redir -> /<file>.
Usage: python range_server.py [port] [file]   (default port 8765)
Deployed to the Windows laptop; run there so the TV can reach it
over LAN. Delete/quit with Ctrl-C.
"""
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
FILE = sys.argv[2] if len(sys.argv) > 2 else "spike-clear.mkv"
DATA = open(FILE, "rb").read()
print(f"range_server: serving {FILE} ({len(DATA)} bytes) on 0.0.0.0:{PORT}", flush=True)

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        if self.path == "/redir":
            self.send_response(307); self.send_header("Location", "/" + FILE)
            self.send_header("Content-Length", "0"); self.end_headers(); return
        if self.path != "/" + FILE:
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
            self.end_headers(); self.wfile.write(body); return
        self.send_response(200)
        self.send_header("Content-Length", str(len(DATA)))
        self.end_headers(); self.wfile.write(DATA)

HTTPServer(("0.0.0.0", PORT), H).serve_forever()
