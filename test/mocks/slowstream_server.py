#!/usr/bin/env python3
"""Mock server with a slow, silent prefill.

POST /v1/chat/completions stays completely quiet for PREFILL_SILENCE_S
(default 5 s) - like llama-server does while processing a prompt - then
streams a short answer. Regression target: the client must not kill the
stream during the silence (an idle/low-speed timeout used to abort it after
CONNECT_TIMEOUT seconds, which tests set to 1 s).
"""
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8091
SILENCE = float(os.environ.get("PREFILL_SILENCE_S", "5"))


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
            self._json({"model_path": "/models/slow.gguf", "build_info": "b-slow",
                        "total_slots": 1, "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "slow-model"}]})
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

        def sse(word):
            self.wfile.write(b"data: " + json.dumps(
                {"choices": [{"index": 0,
                              "delta": {"content": word + " "},
                              "finish_reason": None}]}).encode() + b"\n\n")
            self.wfile.flush()

        sse("slow")            # first byte arrives immediately...
        time.sleep(SILENCE)    # ...then total silence mid-stream (stall)
        sse("stream")
        sse("ok")
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()