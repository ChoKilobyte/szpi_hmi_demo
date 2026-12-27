#!/usr/bin/env python3
"""Reference OTA HTTP server implementing /api/ota/v1/* endpoints.

Can serve a release directory on chobist LAN directly (plain HTTP, no token
required, Cache-Control: no-store on manifest), or run with --require-token to
emulate the VPS Token gateway (requires Authorization: Bearer <token>).

Usage:
  python3 tools/ota_mock_server.py --release-dir build/ota_release/2 \
      --manifest build/ota_release/2/manifest.json \
      --manifest-sig build/ota_release/2/manifest.json.sig --port 5000

In release-dir mode the server looks for <dir>/manifest.json and
<dir>/manifest.json.sig and serves files under <dir>/api/ota/v1/files/<seq>/<name>.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse


def make_handler(root: Path, manifest_path: Path, sig_path: Path, token: str | None):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def _send(self, code: int, body: bytes, ctype: str, cache: str, etag: str | None = None):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", cache)
            if etag:
                self.send_header("ETag", etag)
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)

        def _auth_ok(self) -> bool:
            if token is None:
                return True
            return self.headers.get("Authorization", "") == f"Bearer {token}"

        def do_HEAD(self):
            self.do_GET()

        def do_GET(self):
            u = urlparse(self.path)
            path = u.path
            qs = parse_qs(u.query)
            channel = qs.get("channel", ["stable"])[0]

            if token is not None and not self._auth_ok():
                self._send(401, b'{"error":"unauthorized"}', "application/json", "no-store")
                return

            if path.startswith("/api/ota/v1/devices/") and path.endswith("/manifest"):
                try:
                    expected_ch = json.loads(manifest_path.read_bytes()).get("channel", "stable")
                except Exception:
                    expected_ch = "stable"
                if channel != expected_ch:
                    self._send(404, b"channel not found", "text/plain", "no-store")
                    return
                body = manifest_path.read_bytes()
                self._send(200, body, "application/json", "no-store")
                return

            if path.startswith("/api/ota/v1/devices/") and path.endswith("/manifest.sig"):
                body = sig_path.read_bytes()
                self._send(200, body, "application/octet-stream", "no-store")
                return

            if path.startswith("/api/ota/v1/files/"):
                rel = path[len("/api/ota/v1/files/"):]
                if ".." in rel or rel.startswith("/"):
                    self._send(400, b"bad path", "text/plain", "no-store")
                    return
                fp = root / "api/ota/v1/files" / rel
                if not fp.is_file():
                    self._send(404, b"not found", "text/plain", "no-store")
                    return
                body = fp.read_bytes()
                etag = hashlib.sha256(body).hexdigest()
                self._send(200, body, "application/octet-stream",
                           "public, max-age=31536000, immutable", etag)
                return

            self._send(404, b"not found", "text/plain", "no-store")
        do_POST = do_GET

    return Handler


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--release-dir", type=Path, required=True)
    ap.add_argument("--manifest", type=Path, default=None)
    ap.add_argument("--manifest-sig", type=Path, default=None)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=5000)
    ap.add_argument("--require-token", default=None,
                    help="if set, require this Bearer token on every request (VPS gateway emulation)")
    args = ap.parse_args()
    root = args.release_dir.resolve()
    mp = (args.manifest or root / "manifest.json").resolve()
    sp = (args.manifest_sig or root / "manifest.json.sig").resolve()
    server = ThreadingHTTPServer((args.host, args.port), make_handler(root, mp, sp, args.require_token))
    print(f"serving OTA endpoints on http://{args.host}:{args.port} (token required: {bool(args.require_token)})")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
