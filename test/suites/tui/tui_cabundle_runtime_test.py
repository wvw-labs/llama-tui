#!/usr/bin/env python3
"""T20: /set CA_BUNDLE applies at runtime.

find_ca_bundle() folded the override into its one-time static initializer:
the startup connect (which fails without a CA) cached the empty result, so
/set CA_BUNDLE after that never applied. The override is now read on every
request; only the automatic probe is cached.
"""
import os
import socket
import ssl
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, TuiApp

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)))))
from tui_tls_test import make_cert  # reuse the cert generator

COLS, ROWS = 100, 30


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _json(self, obj):
        import json
        body = json.dumps(obj).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/props":
            self._json({"model_path": "/models/tls.gguf", "build_info": "b-tls",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "tls"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"})

    def do_POST(self):
        import json
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(b'data: {"choices":[{"index":0,"delta":{"content":"tls ok"},"finish_reason":null}]}\n\n')
        self.wfile.write(b'data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\n')
        self.wfile.write(b"data: [DONE]\n\n")


def main() -> int:
    checks = Checks()
    try:
        import cryptography  # noqa: F401
    except ImportError:
        print("SKIP: cryptography not available")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        cert, key = make_cert(tmp)
        srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(cert, key)
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
        port = srv.server_address[1]
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        url = "https://127.0.0.1:%d" % port

        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(2.0)
            # startup connect failed (no CA); now set the bundle at runtime
            tui.send_line("/set CA_BUNDLE=" + cert)
            tui.pump(0.5)
            tui.send_line("/connect")
            tui.pump(2.0)
            tui.send_line("hi")
            tui.pump(2.0)
            text = tui.text

    checks.expect_in("connected after runtime CA_BUNDLE", "tls ok", text)
    srv.shutdown()
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())