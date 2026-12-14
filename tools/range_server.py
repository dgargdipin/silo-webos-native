#!/usr/bin/env python3
"""Range-capable HTTP server for device fixtures and throughput benchmarks.

Usage: python range_server.py [port] [path]      (default port 8765)

`path` is a file or a directory. A directory serves every regular file directly
inside it, read on demand. A name starting with `noetag-` is served without a
validator on purpose: real links exist whose origin sends neither ETag nor
Last-Modified, and the app must still offer resume, explicitly marked unverified.

Two things this deliberately does NOT do, because they make the server, not the
TV, the bottleneck (measured: 24 Mbit/s of a 300+ Mbit/s LAN):
  * it does not read a whole file to answer one range request,
  * it does not re-hash a file per request.
The body of a range is streamed from a file handle in bounded chunks, and each
file is hashed once, on first use, then cached. Keep-alive is on (HTTP/1.1 with
explicit Content-Length) and requests are served on threads, so the client's
connection reuse is exercised the way a CDN would exercise it.

`GET /stats` returns request/byte/connection counters as JSON: the fixture says
what it actually served instead of letting a benchmark infer it.
"""
import hashlib
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
TARGET = sys.argv[2] if len(sys.argv) > 2 else "spike-clear.mkv"
CHUNK = 64 * 1024

if os.path.isdir(TARGET):
    ROOT = os.path.abspath(TARGET)
    FILE = None
    print(f"range_server: serving {ROOT} on 0.0.0.0:{PORT}", flush=True)
else:
    ROOT = None
    FILE = os.path.basename(TARGET)
    print(f"range_server: serving {FILE} ({os.path.getsize(TARGET)} bytes) "
          f"on 0.0.0.0:{PORT}", flush=True)

_lock = threading.Lock()
_cache = {}   # path -> (size, etag)
_stats = {"requests": 0, "rangeRequests": 0, "nonRangeRequests": 0,
          "bytesSent": 0, "connections": 0, "refused": 0}


def omit_validator(name):
    return os.path.basename(name).startswith("noetag-")


def throttle_bytes_per_second(name):
    """Test hook: `slow-<name>` is served at a capped rate.

    A source that cannot keep up is the case the player must survive honestly:
    a cushion that empties is a visible hold, never silent frame drops. The cap
    is a name prefix so a device batch needs no second server or configuration.
    """
    base = os.path.basename(name)
    if not base.startswith("slow-"):
        return 0
    return 4 * 1024 * 1024  # 4 MiB/s = 32 Mbit/s, below a 4K remux's rate


def file_info(path):
    """Size and a strong validator, computed once per file."""
    size = os.path.getsize(path)
    with _lock:
        hit = _cache.get(path)
        if hit and hit[0] == size:
            return hit
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(block)
    info = (size, '"' + digest.hexdigest()[:32] + '"')
    with _lock:
        _cache[path] = info
    return info


def resolve(name):
    """The file this request names, or None when it names nothing we serve."""
    stripped = name[len("slow-"):] if name.startswith("slow-") else name
    if ROOT is None:
        return TARGET if stripped == FILE else None
    if not stripped or "/" in stripped or "\\" in stripped or stripped in (".", ".."):
        return None
    path = os.path.join(ROOT, stripped)
    return path if os.path.isfile(path) else None


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def setup(self):
        super().setup()
        with _lock:
            _stats["connections"] += 1

    def _count(self, key, n=1):
        with _lock:
            _stats[key] += n

    def do_GET(self):
        name = self.path.lstrip("/").split("?", 1)[0]
        if name == "stats":
            with _lock:
                body = json.dumps(_stats).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/redir" and FILE is not None:
            self.send_response(307)
            self.send_header("Location", "/" + FILE)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        path = resolve(name)
        if path is None:
            self._count("refused")
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        size, etag = file_info(path)
        cap = throttle_bytes_per_second(name)
        self._count("requests")
        rng = self.headers.get("Range", "")
        if rng.startswith("bytes=") and "-" in rng:
            s, _, e = rng[6:].partition("-")
            start = int(s) if s else 0
            end = int(e) if e else size - 1
            end = min(end, size - 1)
            if start > end or start >= size:
                self._count("refused")
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            length = end - start + 1
            self._count("rangeRequests")
            self.send_response(206)
            self.send_header("Content-Length", str(length))
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.send_header("Accept-Ranges", "bytes")
            if not omit_validator(name):
                self.send_header("ETag", etag)
            self.end_headers()
            sent = 0
            began = time.monotonic()
            with open(path, "rb") as fh:
                fh.seek(start)
                while sent < length:
                    block = fh.read(min(CHUNK, length - sent))
                    if not block:
                        break
                    self.wfile.write(block)
                    sent += len(block)
                    if cap:
                        # Pace the body to the cap: a throttled origin, not a
                        # burst followed by silence.
                        ahead = sent / cap - (time.monotonic() - began)
                        if ahead > 0:
                            time.sleep(min(ahead, 0.5))
            self._count("bytesSent", sent)
            return
        self._count("nonRangeRequests")
        self.send_response(200)
        self.send_header("Content-Length", str(size))
        self.send_header("Accept-Ranges", "bytes")
        if not omit_validator(name):
            self.send_header("ETag", etag)
        self.end_headers()
        sent = 0
        with open(path, "rb") as fh:
            for block in iter(lambda: fh.read(CHUNK), b""):
                self.wfile.write(block)
                sent += len(block)
        self._count("bytesSent", sent)


ThreadingHTTPServer.daemon_threads = True
ThreadingHTTPServer(("0.0.0.0", PORT), H).serve_forever()
