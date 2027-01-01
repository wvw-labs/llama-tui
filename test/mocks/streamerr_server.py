#!/usr/bin/env python3
"""Mock for the T11 test: streams that break in instructive ways.

STREAM_MODE=error      -> content, then data: {"error": {...}}, no [DONE]
STREAM_MODE=truncated  -> content, then the connection closes (no [DONE])
STREAM_MODE=ok         -> content + [DONE] (sanity)
"""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

MODE = os.environ.get("STREAM_MODE", "ok")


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
            self._json({"model_path": "/models/se.gguf", "build_info": "b-se",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "se"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        sse({"choices": [{"index": 0,
                          "delta": {"content": "partial "},
                          "finish_reason": None}]})
        if MODE == "error":
            sse({"error": {"code": 503, "message": "server exploded mid-stream",
                           "type": "server_error"}})
            return
        if MODE == "truncated":
            return  # close without [DONE]
        sse({"choices": [{"index": 0, "delta": {"content": "answer."},
                          "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()