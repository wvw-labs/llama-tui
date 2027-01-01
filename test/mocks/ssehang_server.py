#!/usr/bin/env python3
"""Mock that accepts the chat connection but sends nothing for HANG_SECS.

T10: with SSE_TIMEOUT shorter than the hang, the client must report the
stream timeout (not "HTTP 0"): the server holds the connection open while
it "processes" - no response headers at all.
"""
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HANG = int(os.environ.get("HANG_SECS", "10"))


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
            self._json({"model_path": "/models/hang.gguf", "build_info": "b-hang",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "hang"}]})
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
        time.sleep(HANG)  # hold the connection without sending anything
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        for word in ["late", "answer."]:
            self.wfile.write(b'data: {"choices":[{"index":0,"delta":{"content":"'
                             + word.encode() + b' "},"finish_reason":null}]}\n\n')
            self.wfile.flush()
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()