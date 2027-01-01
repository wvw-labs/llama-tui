#!/usr/bin/env python3
"""Mock that rejects EVERY chat request with a parse-error 400.

T05: the bad-request self-healing must not destroy the loaded history -
with a permanent 400 the turn fails and the history before the turn stays
byte-identical.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8091

ERR400 = {"error": {"code": 400, "message":
    "[json.exception.parse_error.101] parse error at line 1, column 1: "
    "attempting to parse an empty input; check that your input string or "
    "stream contains the expected JSON", "type": "invalid_request_error"}}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/props":
            self._json({"model_path": "/models/a400.gguf", "build_info": "b-a400",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "a400"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)) or 0)
        if self.path == "/tools":
            self._json({"plain_text_response": "ok"})
            return
        if self.path == "/v1/chat/completions":
            self._json(ERR400, 400)
            return
        self._json({"error": "not found"}, 404)


ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()