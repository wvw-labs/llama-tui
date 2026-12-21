#!/usr/bin/env python3
"""Mock llama-server that rejects the third chat request as context-exhausted
(HTTP 400, llama-server style error; by then the client has history to trim)
and answers normally afterwards. The client must drop old history and retry
the round instead of giving up."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8093


class Handler(BaseHTTPRequestHandler):
    requests = 0

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        body = json.dumps({"model_path": "/models/mock.gguf", "build_info": "b-mock",
                           "total_slots": 1,
                           "default_generation_settings": {"n_ctx": 512}}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
        if self.path != "/v1/chat/completions":
            body = b'{"error":"not found"}'
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        Handler.requests += 1
        if Handler.requests == 3:
            body = json.dumps({"error": {"message":
                "Context size exceeds the available context (512 tokens), "
                "try reducing the number of tokens to return"}}).encode()
            self.send_response(400)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        sse({"choices": [{"index": 0, "delta": {"content": "recovered after trim "},
                          "finish_reason": None}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()