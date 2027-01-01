#!/usr/bin/env python3
"""Mock for the T19 test: a slow NON-streaming completion.

The compact summary (COMPACT=3) is a stream:false request. The mock holds it
for DELAY_SECS before answering - longer than TOOL_TIMEOUT (set to 1 s by
the test), shorter than SSE_TIMEOUT (30 s). Before the fix the request used
TOOL_TIMEOUT as its idle deadline and died at 1 s.
"""
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DELAY = float(os.environ.get("DELAY_SECS", "3"))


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
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 20}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "slow"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return
        if not body.get("stream", True):
            time.sleep(DELAY)  # the slow summary
            self._json({"choices": [{"index": 0,
                                     "message": {"role": "assistant",
                                                 "content": "SLOW SUMMARY"},
                                     "finish_reason": "stop"}],
                        "usage": {"prompt_tokens": 10, "completion_tokens": 3}})
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(b'data: {"choices":[{"index":0,"delta":{"content":"ok "},"finish_reason":null}]}\n\n')
        self.wfile.write(b'data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\n')
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()